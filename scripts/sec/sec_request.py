"""One bounded SEC operation and one tagged reply per helper process."""
import asyncio
from contextlib import asynccontextmanager, closing, suppress
import json
import logging
import os
from pathlib import Path
import re
import signal
import sqlite3
import sys
import threading
from urllib.parse import urlsplit

# Same accepted header forms as the dock. Check control characters before stripping.
_ADDRESS = (
    r"[A-Za-z0-9!#$%&'*+/=?^_{}|~-]+(?:\.[A-Za-z0-9!#$%&'*+/=?^_{}|~-]+)*@"
    r"(?:[A-Za-z0-9](?:[A-Za-z0-9-]{0,61}[A-Za-z0-9])?\.)+[A-Za-z]{2,63}"
)
_CONTACT = re.compile(rf"([^@]+?) +(\(?)({_ADDRESS})(\)?)")
_TAGS = {"filings": "FILINGS_DATA", "signals": "INSIDER_SIGNALS_DATA",
         "transactions": "TRANSACTIONS_DATA", "financials": "FINANCIALS_DATA"}


class RequestProblem(Exception):
    """A local or data issue with a safe explanation for the user."""


def contact():
    agent = os.environ.get("SEC_API_USER_AGENT", "")
    match = _CONTACT.fullmatch(agent.strip()) if len(agent) <= 384 and agent.isprintable() else None
    if (not match or not any(letter.isalpha() for letter in match[1])
            or bool(match[2]) != bool(match[4]) or len(match[3]) > 254):
        raise RequestProblem("Set SEC_API_USER_AGENT to your name or organization and contact email.")
    return agent.strip(), match[1], match[3]


def redact(text, identity):
    if identity:
        agent, name, email = identity
        for private in (agent, email):
            text = re.sub(re.escape(private), "[contact]", text, flags=re.IGNORECASE)
        for private in {name, " ".join(name.split())}:
            text = re.sub(r"(?<!\w)" + re.escape(private) + r"(?!\w)", "[contact]", text, flags=re.IGNORECASE)
    text = text.replace(str(Path.home()), "~")
    limit = 192 * 1024
    if len(text) > limit:
        text = text[:limit] + "\n[Diagnostic exceeded the character limit.]"
    return text


class DiagnosticFormatter(logging.Formatter):
    def __init__(self, identity):
        super().__init__("%(levelname)s %(name)s %(message)s")
        self.identity = identity

    def format(self, record):
        return redact(super().format(record), self.identity)


# CopeTech-Edgar spaces attempts (including retries and documents) per client.
# The stock overlay and the explicit reports each get one client at 4 requests/s.
# Lock across subprocesses, including concurrent windows, CLI calls and restarts.
_INTERVAL = 0.25


@asynccontextmanager
async def request_slot(kind):
    root = Path.home() / ".cache" / "Sentinel" / "sec"
    root.mkdir(parents=True, exist_ok=True)
    slot = "overlay" if kind == "signals" else "report"
    with closing(sqlite3.connect(root / f"{slot}.sqlite", timeout=0)) as lock:
        try:
            async with asyncio.timeout(60):
                while True:
                    try:
                        lock.execute("BEGIN IMMEDIATE")
                        break
                    except sqlite3.OperationalError as exc:
                        if getattr(exc, "sqlite_errorcode", None) != sqlite3.SQLITE_BUSY:
                            raise
                        await asyncio.sleep(_INTERVAL)
        except TimeoutError as exc:
            raise RequestProblem("Another SEC request is still running. Wait for it to finish.") from exc
        # The previous helper may have sent a request immediately before releasing its lock.
        await asyncio.sleep(_INTERVAL)
        yield


async def filing_page(client, ticker, form):
    if form in ("", "All"):
        forms = ["10-K", "10-Q", "8-K", "4", "4/A"]
    elif form in ("4", "Form 4"):
        forms = ["4", "4/A"]
    else:
        forms = [form]
    days = 730 if "10-K" in forms else 365 if "10-Q" in forms else 90
    page = await client.filings.query(ticker, forms, days_back=days, limit=500)
    meta = page["metadata"]
    if "ticker_not_found" in meta["warnings"]:
        raise RequestProblem("SEC could not find this ticker. Check the equity symbol.")
    if "submissions_not_found" in meta["warnings"]:
        raise RequestProblem("SEC has no submissions for this ticker. Check the equity symbol.")
    meta["daysBack"] = days
    page["symbol"] = ticker
    return page


async def query(client, kind, ticker, argument):
    if kind == "filings":
        return await filing_page(client, ticker, argument)
    if kind == "transactions":
        return await client.ownership.transactions(ticker)
    if kind == "signals":
        if argument and (not argument.isascii() or not argument.isdigit()
                         or len(argument) > 5 or not 1 <= int(argument) <= 36500):
            raise RequestProblem("Enter a lookback of 1 to 36500 days.")
        return await client.ownership.signals(ticker, days_back=int(argument or 180))
    from sec_statements import statements

    report = await statements(client, ticker)
    if not report:
        raise RequestProblem("No financial summary available. Check the equity ticker.")
    return report


def watch_cancellation(watch_stdin):
    loop = asyncio.get_running_loop()
    task = asyncio.current_task()

    def cancel_once():
        if not task.done() and not task.cancelling():
            task.cancel()

    def stop(*_):
        with suppress(RuntimeError):  # The loop may have closed after a normal reply.
            loop.call_soon_threadsafe(cancel_once)

    def watch(fd):
        with suppress(OSError):
            os.read(fd, 1)
        stop()

    if watch_stdin:
        # QProcess closes its input on cancellation. Reading the raw fd also works
        # on Windows, where terminate() cannot unwind an asyncio console program.
        threading.Thread(target=watch, args=(sys.stdin.fileno(),), daemon=True).start()
    previous = {sig: signal.signal(sig, stop) for sig in (signal.SIGINT, signal.SIGTERM)}
    return previous


async def fetch(kind, ticker, argument, user_agent, watch_stdin):
    previous = watch_cancellation(watch_stdin)
    try:
        if kind == "financials":
            from sec_statements import statement_client as make_client
        else:
            from copetech_sec import EdgarClient as make_client

        async with request_slot(kind):
            client = make_client(user_agent=user_agent, rate_limit_sleep=_INTERVAL)
            try:
                return await query(client, kind, ticker, argument)
            finally:
                # Cancellation can also arrive during the close after a successful query.
                close = asyncio.create_task(client.close())
                try:
                    await asyncio.shield(close)
                except asyncio.CancelledError:
                    await close
                    raise
    finally:
        for sig, handler in previous.items():
            signal.signal(sig, handler)


def explanation(exc):
    if isinstance(exc, RequestProblem):
        return str(exc)
    if isinstance(exc, (KeyboardInterrupt, asyncio.CancelledError)):
        return "SEC request cancelled."
    if isinstance(exc, ImportError):
        return "SEC helper unavailable. Run uv sync in scripts to install CopeTech-Edgar."
    if isinstance(exc, (PermissionError, sqlite3.Error)):
        return "Cannot use the local SEC cache. Check write permissions and available space."
    status = getattr(exc, "status_code", None)
    if status in (401, 403):
        return f"SEC denied access (HTTP {status}). Check your SEC contact and wait before retrying."
    if status in (429, 503):
        return f"SEC is limiting requests (HTTP {status}). Wait before retrying."
    if status == 404:
        return "SEC resource not found (HTTP 404). Check the ticker and filing type."
    if status and status >= 400:
        return f"SEC request failed (HTTP {status}). Check the request or try again later."
    if isinstance(exc, (OSError, TimeoutError)) or getattr(exc, "retryable", False):
        return "Could not reach SEC. Check your connection and try again later."
    return "Could not read the SEC response. Review the details and try again."


def main(kind):
    args = sys.argv[1:]
    watch_stdin = args[-1:] == ["--watch-stdin"]
    if watch_stdin:
        args.pop()
    identity = None
    try:
        if not args or not args[0].strip():
            raise RequestProblem("Enter an equity ticker.")
        identity = contact()
        handler = logging.StreamHandler()
        handler.setFormatter(DiagnosticFormatter(identity))
        # The provider's INFO and DEBUG streams include the user agent and headers.
        logging.basicConfig(level=logging.WARNING, handlers=[handler], force=True)
        result = asyncio.run(fetch(kind, args[0].strip().upper(), args[1] if len(args) > 1 else "",
                                   identity[0], watch_stdin))
        body = json.dumps(result, allow_nan=False, separators=(",", ":"))
    except (Exception, asyncio.CancelledError, KeyboardInterrupt) as exc:
        details = f"{type(exc).__name__}: {exc}"
        endpoint = getattr(exc, "url", "")
        if endpoint:
            url = urlsplit(endpoint)
            details += f"\nGET {url.scheme}://{url.hostname}{url.path}"
        print("ERROR_DATA:" + json.dumps({"error": explanation(exc), "details": redact(details, identity)}))
        return 130 if isinstance(exc, (KeyboardInterrupt, asyncio.CancelledError)) else 1
    print(f"{_TAGS[kind]}:{body}")
    return 0
