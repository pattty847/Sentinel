#include "SecContact.hpp"
#include "config/AgentHostMode.hpp"
#include "SentinelLogging.hpp"
#include <QDir>
#include <QRegularExpression>
#include <QSettings>
#include <algorithm>

namespace {
constexpr auto contactKey = "sec/contact";

// Keep in sync with scripts/sec/sec_request.py. Check before trimming so CR/LF
// cannot turn an otherwise valid contact into an additional HTTP header.
bool printable(const QString& value) {
    return std::all_of(value.cbegin(), value.cend(), [](QChar c) { return c.isPrint(); });
}

bool validName(const QString& name) {
    return printable(name) && !name.contains('@') &&
           std::any_of(name.cbegin(), name.cend(), [](QChar c) { return c.isLetter(); });
}

bool validEmail(const QString& email) {
    static const QRegularExpression pattern(QStringLiteral(
        R"(\A[A-Za-z0-9!#$%&'*+/=?^_{}|~-]+(?:\.[A-Za-z0-9!#$%&'*+/=?^_{}|~-]+)*@)"
        R"((?:[A-Za-z0-9](?:[A-Za-z0-9-]{0,61}[A-Za-z0-9])?\.)+[A-Za-z]{2,63}\z)"));
    return email.size() <= 254 && pattern.match(email).hasMatch();
}

bool validAgent(const QString& text) {
    if (text.size() > 384 || !printable(text)) return false;
    const auto trimmed = text.trimmed();
    const auto split = trimmed.lastIndexOf(' ');
    if (split < 1 || !validName(trimmed.left(split))) return false;
    auto email = trimmed.mid(split + 1);
    if (email.startsWith('(') && email.endsWith(')')) email = email.mid(1, email.size() - 2);
    return validEmail(email);
}

QString writeContact(const QString& value) {
    QSettings settings(QSettings::defaultFormat(), QSettings::UserScope, "Sentinel", "SentinelGUI");
    settings.setFallbacksEnabled(false);
    if (value.isEmpty()) settings.remove(contactKey);
    else settings.setValue(contactKey, value);
    settings.sync();
    if (settings.status() == QSettings::NoError) return {};
    sLog_Warning("Could not update local SEC contact settings");
    return QStringLiteral("Could not update the saved contact. Check your settings permissions.");
}
}

SecContact& SecContact::instance() {
    static SecContact contact;
    return contact;
}

SecContact::State SecContact::current() const {
    QSettings settings(QSettings::defaultFormat(), QSettings::UserScope, "Sentinel", "SentinelGUI");
    settings.setFallbacksEnabled(false);
    const bool stored = settings.contains(contactKey);
    const auto env = AgentHostMode::active() ? QString{} : qEnvironmentVariable("SEC_API_USER_AGENT");
    if (!env.isEmpty() && validAgent(env)) return {Source::Environment, env.trimmed(), stored};
    if (!m_session.isEmpty() && m_sessionScope == settings.fileName())
        return {Source::Session, m_session, stored, !env.isEmpty()};
    if (!env.isEmpty()) return {Source::InvalidEnvironment, {}, stored, true};
    if (!stored) return {};
    const auto saved = settings.value(contactKey).toString();
    if (validAgent(saved)) return {Source::Saved, saved.trimmed(), true};
    return {Source::InvalidSaved, {}, true};
}

QString SecContact::validationError(const QString& name, const QString& email) {
    if (!validName(name)) return QStringLiteral("Enter your name or organization.");
    if (!printable(email) || !validEmail(email.trimmed()))
        return QStringLiteral("Enter an email with a valid domain.");
    if (name.size() + email.size() + 1 > 384)
        return QStringLiteral("Shorten the contact to 384 characters or fewer.");
    return {};
}

QString SecContact::apply(const QString& name, const QString& email, bool remember) {
    const auto error = validationError(name, email);
    if (!error.isEmpty()) return error;
    const auto state = current();
    if (state.source == Source::Environment)
        return QStringLiteral("SEC_API_USER_AGENT is managed outside Sentinel.");
    if (state.invalidEnvironment && remember)
        return QStringLiteral("Correct SEC_API_USER_AGENT before saving a contact.");
    const auto agent = name.trimmed() + ' ' + email.trimmed();
    if (remember || state.source == Source::Saved) {
        const auto failure = writeContact(remember ? agent : QString{});
        if (!failure.isEmpty()) return failure;
    }
    QSettings settings(QSettings::defaultFormat(), QSettings::UserScope, "Sentinel", "SentinelGUI");
    m_sessionScope = settings.fileName();
    m_session = remember ? QString{} : agent;
    emit changed();
    return {};
}

QString SecContact::forget() {
    if (current().stored) {
        const auto failure = writeContact({});
        if (!failure.isEmpty()) return failure;
    }
    m_session.clear();
    m_sessionScope.clear();
    emit changed();
    return {};
}

QString SecContact::redact(QString text, const QString& agent) {
    text.replace(QDir::homePath(), QStringLiteral("~"));
    if (agent.isEmpty()) return text;
    const auto split = agent.lastIndexOf(' ');
    if (split < 1) return text;
    const auto name = agent.left(split).simplified();
    const auto email = agent.mid(split + 1).remove('(').remove(')');
    text.replace(agent, QStringLiteral("[contact]"), Qt::CaseInsensitive);
    text.replace(email, QStringLiteral("[contact]"), Qt::CaseInsensitive);
    const QRegularExpression identity(QStringLiteral(R"((?<!\w)%1(?!\w))").arg(QRegularExpression::escape(name)),
                                      QRegularExpression::CaseInsensitiveOption);
    return text.replace(identity, QStringLiteral("[contact]"));
}
