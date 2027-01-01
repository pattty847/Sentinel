"""One Company Facts snapshot for a bounded, period-end financial comparison."""
from collections import Counter
from datetime import datetime, timezone
from copetech_sec import EdgarClient, SECDataFetcher


class _StatementFetcher(SECDataFetcher):
    """Reuse the acquisition, even when the provider silently skips a disk cache write."""

    _snapshot = None

    async def get_company_facts(self, ticker, use_cache=True):
        # The summary and series services both call this public method. They run
        # sequentially below. The instance belongs to a single helper invocation.
        if self._snapshot is None:
            self._snapshot = ticker, await super().get_company_facts(ticker, use_cache=use_cache)
        symbol, facts = self._snapshot
        if ticker != symbol:
            raise ValueError("A financial snapshot cannot span issuers.")
        return facts


def statement_client(**options):
    # Keep 0.2.0's constructor injection in one place. EdgarClient.close()
    # closes the injected fetcher's sessions as for an ordinary EdgarClient.
    return EdgarClient(_fetcher=_StatementFetcher(**options))


_HISTORY = {"annual": 6, "quarterly": 8}
_LINES = {
    "income": [
        ("revenue", "Revenue", "USD"),
        ("cost_of_revenue", "Cost of revenue", "USD"),
        ("gross_profit", "Gross profit", "USD"),
        ("rnd_expense", "R&D expense", "USD"),
        ("operating_income", "Operating income", "USD"),
        ("net_income", "Net income", "USD"),
        ("basic_eps", "Basic EPS", "USD/shares"),
        ("diluted_eps", "Diluted EPS", "USD/shares"),
        ("diluted_shares", "Diluted shares", "shares"),
    ],
    "balance": [
        ("total_assets", "Total assets", "USD"),
        ("current_assets", "Current assets", "USD"),
        ("cash_equivalents", "Cash & equivalents", "USD"),
        ("total_liabilities", "Total liabilities", "USD"),
        ("current_liabilities", "Current liabilities", "USD"),
        ("stockholders_equity", "Equity", "USD"),
    ],
    "cash": [
        ("operating_cash_flow", "Operating cash flow", "USD"),
        ("capex", "Capital expenditure", "USD"),
        ("fcf", "Free cash flow", "USD"),
        ("dep_amort", "Depreciation & amort.", "USD"),
        ("sbc", "Stock compensation", "USD"),
    ],
}


async def _history(client, ticker, metric, unit, frequency, limit):
    page = await client.financials.series(
        ticker, metric=metric, frequency=frequency, alignment="period_end",
        basis="canonical", include_provenance=True, refresh=False,
    )
    if not page:
        return [], []
    if (page["symbol"] != ticker or page["metric"] != metric or page["frequency"] != frequency
            or page["alignment"] != "period_end" or page["basis"] != "canonical"):
        raise ValueError("Unexpected financial series identity or alignment.")
    observations = page["observations"]
    counts = Counter(point["periodEnd"] for point in observations)
    # Different windows can have the same end. Never silently pick one or
    # average the values into a period that was never reported.
    ambiguous = [end for end, count in counts.items() if count > 1]
    warnings = [f"Multiple reporting windows ended on {end}. Value omitted." for end in ambiguous[-limit:]]
    unique = [p for p in observations if counts[p["periodEnd"]] == 1]
    rows = sorted(unique, key=lambda p: p["periodEnd"])[-limit:]
    for point in rows:
        if point["unit"] != unit or point["alignedAt"] != point["periodEnd"]:
            raise ValueError("Unexpected financial series unit or period end.")
    # Retain the actual source filings, inputs, availability dates and quality
    # flags rather than trying to reconstruct a quarter from summary labels.
    return rows, warnings


async def statements(client, ticker):
    facts = await client.companies.facts(ticker)
    if not facts:
        return None
    summary = await client.financials.summary(ticker)
    report = summary or {"ticker": ticker, "entityName": facts.get("entityName"), "cik": facts.get("cik")}
    for history in report.values():
        if isinstance(history, dict):
            for cadence, limit in _HISTORY.items():
                if cadence in history:
                    history[cadence] = sorted(history[cadence], key=lambda p: p.get("date") or "")[-limit:][::-1]
    lines = []
    for group, metrics in _LINES.items():
        for metric, label, unit in metrics:
            line = {"metric": metric, "label": label, "group": group, "unit": unit}
            for frequency, limit in _HISTORY.items():
                points, warnings = await _history(client, ticker, metric, unit, frequency, limit)
                line[frequency] = points
                if warnings:
                    line[frequency + "Warnings"] = warnings
            if any(line[frequency] for frequency in _HISTORY):
                lines.append(line)
    if not lines and not summary:
        return None
    report["statements"] = lines
    report["assembledAt"] = datetime.now(timezone.utc).isoformat()
    return report
