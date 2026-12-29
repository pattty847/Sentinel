#pragma once

#include <QObject>
#include <QString>

// GUI-thread identity shared by the SEC dock and the stock overlay. The
// application environment and layout snapshots never receive the user's edits.
class SecContact final : public QObject {
    Q_OBJECT
public:
    enum class Source { Missing, Environment, InvalidEnvironment, Session, Saved, InvalidSaved };
    struct State {
        Source source = Source::Missing;
        QString userAgent;
        bool stored = false;
        bool invalidEnvironment = false;
        bool ready() const { return !userAgent.isEmpty(); }
    };

    static SecContact& instance();
    State current() const;
    static QString validationError(const QString& name, const QString& email);
    static QString redact(QString text, const QString& agent);
    QString apply(const QString& name, const QString& email, bool remember);
    QString forget();

signals:
    void changed();

private:
    SecContact() = default;
    QString m_session;
    QString m_sessionScope;
};
