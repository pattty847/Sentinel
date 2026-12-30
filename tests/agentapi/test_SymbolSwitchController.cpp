#include "mainwindow/SymbolSwitchController.hpp"
#include "config/AgentHostMode.hpp"
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QPointer>
#include <QTemporaryDir>
#include <gtest/gtest.h>
#include <memory>

struct SymbolSwitchControllerPeer {
    static const QTimer& switchTimer(const SymbolSwitchController& controller) {
        return controller.m_symbolSwitchTimer;
    }
    static const QTimer& retryTimer(const SymbolSwitchController& controller) {
        return controller.m_heldRetryTimer;
    }
    static void fireSwitchTimeout(SymbolSwitchController& controller) {
        controller.m_symbolSwitchTimer.stop();
        QMetaObject::invokeMethod(&controller.m_symbolSwitchTimer, "timeout", Qt::DirectConnection);
    }
    static bool scheduleRetry(SymbolSwitchController& controller, const QString& message) {
        return controller.scheduleRetry(message);
    }
    static void fireRetry(SymbolSwitchController& controller) {
        controller.m_heldRetryTimer.stop();
        QMetaObject::invokeMethod(&controller.m_heldRetryTimer, "timeout", Qt::DirectConnection);
    }
};

class SymbolSwitchControllerTest : public testing::Test {
protected:
    bool connected = false;
    QString current = "BTC-USD";
    QStringList events;
    std::function<void()> failed;
    std::unique_ptr<SymbolSwitchController> controller;

    void SetUp() override {
        AgentHostMode::resetForTests();
        SymbolSwitchController::Sink sink;
        sink.connected = [this] { return connected; };
        sink.currentSymbol = [this]() -> const QString& { return current; };
        sink.setCurrentSymbol = [this](const QString& symbol) {
            current = symbol;
            events << "current:" + symbol;
        };
        sink.showMessage = [this](const QString& message) { events << "status:" + message; };
        sink.clearMessage = [this] { events << "clear"; };
        sink.inputText = [this](const QString& symbol) { events << "input:" + symbol; };
        sink.chartSwitchState = [this](const QString& held, const QString& pending,
                                      const QString& symbol, const QString& reason) {
            events << QString("chart:%1|%2|%3|%4").arg(held, pending, symbol, reason);
        };
        sink.subscribe = [this](const QString& symbol) { events << "subscribe:" + symbol; };
        sink.unsubscribe = [this](const QString& symbol) { events << "unsubscribe:" + symbol; };
        sink.supersede = [this] { events << "supersede"; };
        sink.complete = [this](const QString& symbol) { events << "complete:" + symbol; };
        sink.fail = [this](const QString& symbol, const QString& code, const QString& message) {
            events << QString("fail:%1|%2|%3").arg(symbol, code, message);
            if (failed) failed();
        };
        sink.activated = [this](const QString& symbol) {
            EXPECT_TRUE(controller->subscribed());
            current = symbol;
            events << "activate:" + symbol;
        };
        sink.configuredHistory = [this](const QString& symbol) { events << "history:" + symbol; };
        controller = std::make_unique<SymbolSwitchController>(std::move(sink));
    }
    void TearDown() override {
        controller.reset();
        AgentHostMode::resetForTests();
    }
    void connection(bool up) {
        const bool wasConnected = connected;
        connected = up;
        controller->onConnectionStatusChanged(up, wasConnected);
    }
    void holdInitialSymbol() {
        connection(true);
        controller->subscriptionAcknowledged("BTC-USD");
        ASSERT_TRUE(controller->subscribed());
        events.clear();
    }
    void reconnectHeldSymbol() {
        holdInitialSymbol();
        connection(false);
        connection(true);
        ASSERT_FALSE(controller->subscribed());
        events.clear();
    }
};

TEST_F(SymbolSwitchControllerTest, InvalidSymbolHasNoSideEffects) {
    for (const QString symbol : {"", "BTC", "btc-usd", " BTC-USD", "B-USD", "BTC-US!"}) {
        EXPECT_FALSE(controller->subscribeSymbol(symbol)) << qPrintable(symbol);
        EXPECT_TRUE(events.isEmpty());
        EXPECT_TRUE(controller->pendingSymbol().isEmpty());
    }
}

TEST_F(SymbolSwitchControllerTest, AgentHostRefusalPreservesPolicyMessageAndOrder) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QString error;
    ASSERT_TRUE(AgentHostMode::activate(dir.path(), {}, &error)) << qPrintable(error);
    AgentHostMode::setSymbolAllowlist({"BTC-USD"});
    EXPECT_FALSE(controller->subscribeSymbol("ETH-USD"));
    const QString reason = "ETH-USD is excluded by this GUI host session's symbol policy; market availability remains unverified";
    EXPECT_EQ(controller->failureSymbol(), "ETH-USD");
    EXPECT_EQ(controller->failureReason(), reason);
    EXPECT_EQ(events, (QStringList{"chart:||ETH-USD|" + reason, "status:" + reason, "input:BTC-USD"}));
}

TEST_F(SymbolSwitchControllerTest, OfflineRequestSendsOnlyAfterConnectInOriginalOrder) {
    ASSERT_TRUE(controller->subscribeSymbol("ETH-USD"));
    EXPECT_FALSE(SymbolSwitchControllerPeer::switchTimer(*controller).isActive());
    EXPECT_EQ(events, (QStringList{"supersede", "clear", "status:Waiting to connect for ETH-USD...",
                                  "input:ETH-USD", "chart:|ETH-USD||"}));
    events.clear();
    connection(true);
    EXPECT_EQ(events, (QStringList{"chart:|ETH-USD||", "subscribe:ETH-USD",
        "chart:|ETH-USD||", "status:Switching to ETH-USD...", "chart:|ETH-USD||",
        "chart:|ETH-USD||", "chart:|ETH-USD||"}));
    EXPECT_TRUE(SymbolSwitchControllerPeer::switchTimer(*controller).isActive());
}

TEST_F(SymbolSwitchControllerTest, Precise4800msTimeoutAbandonsAndFailsApi) {
    holdInitialSymbol();
    QElapsedTimer elapsed;
    elapsed.start();
    ASSERT_TRUE(controller->subscribeSymbol("ETH-USD"));
    const auto& timer = SymbolSwitchControllerPeer::switchTimer(*controller);
    EXPECT_EQ(timer.interval(), 4800);
    EXPECT_EQ(timer.timerType(), Qt::PreciseTimer);
    EXPECT_TRUE(timer.isSingleShot());
    events.clear();
    QEventLoop loop;
    QTimer watchdog;
    watchdog.setSingleShot(true);
    QObject::connect(&watchdog, &QTimer::timeout, &loop, &QEventLoop::quit);
    failed = [&loop] { loop.quit(); };
    watchdog.start(15000); // Hang bound only; no tight host-speed deadline.
    loop.exec();
    failed = {};
    EXPECT_GE(elapsed.elapsed(), 4800);
    EXPECT_TRUE(controller->pendingSymbol().isEmpty());
    EXPECT_FALSE(timer.isActive());
    EXPECT_EQ(events, (QStringList{"unsubscribe:ETH-USD",
        "chart:BTC-USD||ETH-USD|Switch to ETH-USD timed out", "input:BTC-USD",
        "fail:ETH-USD|switch_timeout|Switch to ETH-USD timed out",
        "status:Switch to ETH-USD timed out", "chart:BTC-USD||ETH-USD|Switch to ETH-USD timed out"}));
    events.clear();
    controller->subscriptionAcknowledged("ETH-USD");
    EXPECT_FALSE(events.contains("activate:ETH-USD"));
}

TEST_F(SymbolSwitchControllerTest, PendingReentryKeepsTimerRegistrationAndDoesNotResend) {
    holdInitialSymbol();
    ASSERT_TRUE(controller->subscribeSymbol("ETH-USD"));
    const auto& timer = SymbolSwitchControllerPeer::switchTimer(*controller);
    const int originalTimerId = timer.timerId();
    ASSERT_TRUE(timer.isActive());
    events.clear();
    ASSERT_TRUE(controller->subscribeSymbol("ETH-USD"));
    // QTimer changes its timer ID when restarted. This checks deadline preservation
    // without a sleep or a tolerance that depends on the host's scheduling speed.
    EXPECT_EQ(timer.timerId(), originalTimerId);
    EXPECT_EQ(events, (QStringList{"chart:BTC-USD|ETH-USD||", "chart:BTC-USD|ETH-USD||",
                                  "input:ETH-USD", "chart:BTC-USD|ETH-USD||"}));
}

TEST_F(SymbolSwitchControllerTest, HeldReconnectRefusalIsRecognizedBeforeLeaseMutation) {
    reconnectHeldSymbol();
    controller->subscriptionRefused(" btc-usd ", 8, "Cap reached");
    EXPECT_EQ(controller->failureSymbol(), "BTC-USD");
    EXPECT_TRUE(SymbolSwitchControllerPeer::retryTimer(*controller).isActive());
    EXPECT_EQ(events, (QStringList{"chart:BTC-USD|||", "status:Cap reached Retrying BTC-USD in 5 s...",
                                  "chart:BTC-USD||BTC-USD|Cap reached"}));
    EXPECT_EQ(controller->lastSubscriptionRefusal(),
              (QJsonObject{{"symbol", "BTC-USD"}, {"maxConnections", 8}, {"message", "Cap reached"}}));
}

TEST_F(SymbolSwitchControllerTest, HeldRetryBackoffIsFiveFifteenSixtyAndStaysCapped) {
    reconnectHeldSymbol();
    for (const int delay : {5000, 15000, 60000, 60000}) {
        controller->subscriptionRefused("BTC-USD", 8, "Cap reached");
        const auto& timer = SymbolSwitchControllerPeer::retryTimer(*controller);
        ASSERT_TRUE(timer.isActive());
        EXPECT_EQ(timer.interval(), delay);
        EXPECT_TRUE(events.contains(QString("status:Cap reached Retrying BTC-USD in %1 s...").arg(delay / 1000)));
        events.clear();
        SymbolSwitchControllerPeer::fireRetry(*controller);
        EXPECT_EQ(events, (QStringList{"status:Reconnecting BTC-USD...", "subscribe:BTC-USD", "chart:BTC-USD|BTC-USD||"}));
        events.clear();
    }
}

TEST_F(SymbolSwitchControllerTest, ExistingLeaseAckMarksSubscribedWithoutActivate) {
    reconnectHeldSymbol();
    controller->subscriptionAcknowledged(" btc-usd ");
    EXPECT_TRUE(controller->subscribed());
    EXPECT_EQ(events, (QStringList{"chart:BTC-USD|BTC-USD||", "clear", "history:BTC-USD", "chart:BTC-USD|||"}));
    EXPECT_FALSE(SymbolSwitchControllerPeer::retryTimer(*controller).isActive());
}

TEST_F(SymbolSwitchControllerTest, DisconnectAbandonsPendingBeforeConnectionControls) {
    holdInitialSymbol();
    ASSERT_TRUE(controller->subscribeSymbol("ETH-USD"));
    events.clear();
    connection(false);
    EXPECT_FALSE(controller->subscribed());
    EXPECT_TRUE(controller->pendingSymbol().isEmpty());
    EXPECT_FALSE(SymbolSwitchControllerPeer::switchTimer(*controller).isActive());
    EXPECT_EQ(events, (QStringList{"input:BTC-USD",
        "fail:ETH-USD|disconnected|Switch to ETH-USD interrupted by disconnection",
        "status:Switch to ETH-USD interrupted by disconnection",
        "chart:BTC-USD||ETH-USD|Switch to ETH-USD interrupted by disconnection",
        "chart:BTC-USD||ETH-USD|Switch to ETH-USD interrupted by disconnection"}));
    events.clear();
    connection(true);
    EXPECT_EQ(events, (QStringList{"subscribe:BTC-USD", "chart:BTC-USD|BTC-USD||",
                                  "input:BTC-USD", "chart:BTC-USD|BTC-USD||"}));
}

TEST_F(SymbolSwitchControllerTest, DefaultConfigAppliesUntilExplicitSelection) {
    controller->serverConfigUpdated({});
    EXPECT_TRUE(events.isEmpty());
    controller->serverConfigUpdated({" eth-usd "});
    EXPECT_EQ(current, "ETH-USD");
    EXPECT_EQ(events, (QStringList{"input:ETH-USD", "current:ETH-USD"}));
    connection(true);
    controller->subscriptionAcknowledged("ETH-USD");
    events.clear();
    controller->serverConfigUpdated({"SOL-USD"});
    EXPECT_TRUE(events.contains("subscribe:SOL-USD"));
    ASSERT_TRUE(controller->subscribeSymbol("ADA-USD"));
    events.clear();
    controller->serverConfigUpdated({"AVAX-USD"});
    EXPECT_TRUE(events.isEmpty());
    EXPECT_EQ(controller->pendingSymbol(), "ADA-USD");
}

TEST_F(SymbolSwitchControllerTest, DefaultConfigDoesNotOverrideRefusedInitialSubscription) {
    connection(true); // Initial selection is not an explicit user selection.
    controller->subscriptionRefused("BTC-USD", 8, "Cap reached");
    events.clear();
    controller->serverConfigUpdated({"ETH-USD"});
    EXPECT_TRUE(events.isEmpty());
    EXPECT_EQ(current, "BTC-USD");
}

TEST_F(SymbolSwitchControllerTest, ActivationPrecedesCompletionAndOldLeaseRelease) {
    holdInitialSymbol();
    ASSERT_TRUE(controller->subscribeSymbol("ETH-USD"));
    events.clear();
    controller->subscriptionAcknowledged("ETH-USD");
    EXPECT_EQ(events, (QStringList{"clear", "activate:ETH-USD", "complete:ETH-USD",
                                  "unsubscribe:BTC-USD", "chart:ETH-USD|||", "chart:ETH-USD|||"}));
}

TEST_F(SymbolSwitchControllerTest, TeardownStopsTimersButKeepsFactsReadableDuringChartDetachment) {
    holdInitialSymbol();
    ASSERT_TRUE(controller->subscribeSymbol("ETH-USD"));
    events.clear();
    controller->stopTimers();
    EXPECT_FALSE(SymbolSwitchControllerPeer::switchTimer(*controller).isActive());
    EXPECT_FALSE(SymbolSwitchControllerPeer::retryTimer(*controller).isActive());
    EXPECT_TRUE(controller->subscribed());
    EXPECT_EQ(controller->pendingSymbol(), "ETH-USD");
    EXPECT_TRUE(events.isEmpty());
}

TEST_F(SymbolSwitchControllerTest, DestructionRetiresArmedTimersWithoutCallingSinks) {
    reconnectHeldSymbol();
    controller->subscriptionRefused("BTC-USD", 8, "Cap reached");
    ASSERT_TRUE(SymbolSwitchControllerPeer::retryTimer(*controller).isActive());
    QPointer<const QTimer> retry = &SymbolSwitchControllerPeer::retryTimer(*controller);
    QPointer<const QTimer> pending = &SymbolSwitchControllerPeer::switchTimer(*controller);
    events.clear();
    controller.reset();
    EXPECT_TRUE(retry.isNull());
    EXPECT_TRUE(pending.isNull());
    QCoreApplication::processEvents();
    EXPECT_TRUE(events.isEmpty());
}

// A server default may arrive while the old held lease is backing off. It does
// not reset the retry deadline the way an explicit user selection does.
TEST_F(SymbolSwitchControllerTest, ConfigSwitchInheritsRetryUntilItsDeadlineFires) {
    reconnectHeldSymbol();
    controller->subscriptionRefused("BTC-USD", 8, "Held cap");
    const auto& retry = SymbolSwitchControllerPeer::retryTimer(*controller);
    const int retryId = retry.timerId();
    controller->serverConfigUpdated({"ETH-USD"});
    ASSERT_EQ(controller->pendingSymbol(), "ETH-USD");
    EXPECT_EQ(retry.timerId(), retryId);
    events.clear();
    SymbolSwitchControllerPeer::fireRetry(*controller);
    EXPECT_TRUE(events.isEmpty());
    EXPECT_EQ(controller->pendingSymbol(), "ETH-USD");
    EXPECT_TRUE(SymbolSwitchControllerPeer::switchTimer(*controller).isActive());
    controller->subscriptionRefused("ETH-USD", 8, "Replacement cap");
    EXPECT_TRUE(retry.isActive());
    EXPECT_EQ(retry.interval(), 15000);
    EXPECT_TRUE(events.contains("status:Replacement cap Retrying BTC-USD in 15 s..."));
}

TEST_F(SymbolSwitchControllerTest, ConfigSwitchRefusalResumesInheritedRetryWithoutRearming) {
    reconnectHeldSymbol();
    controller->subscriptionRefused("BTC-USD", 8, "Held cap");
    const auto& retry = SymbolSwitchControllerPeer::retryTimer(*controller);
    const int retryId = retry.timerId();
    controller->serverConfigUpdated({"ETH-USD"});
    events.clear();
    controller->subscriptionRefused("ETH-USD", 8, "Replacement cap");
    EXPECT_TRUE(controller->pendingSymbol().isEmpty());
    EXPECT_EQ(retry.timerId(), retryId);
    EXPECT_EQ(events, (QStringList{"input:BTC-USD", "chart:BTC-USD||BTC-USD|Held cap",
        "fail:ETH-USD|connection_cap|Replacement cap", "chart:BTC-USD||ETH-USD|Replacement cap"}));
    events.clear();
    SymbolSwitchControllerPeer::fireRetry(*controller);
    EXPECT_EQ(events, (QStringList{"status:Reconnecting BTC-USD...", "subscribe:BTC-USD", "chart:BTC-USD|BTC-USD||"}));
}

TEST_F(SymbolSwitchControllerTest, ConfigSwitchTimeoutResumesInheritedRetryWithoutRearming) {
    reconnectHeldSymbol();
    controller->subscriptionRefused("BTC-USD", 8, "Held cap");
    const int retryId = SymbolSwitchControllerPeer::retryTimer(*controller).timerId();
    controller->serverConfigUpdated({"ETH-USD"});
    events.clear();
    SymbolSwitchControllerPeer::fireSwitchTimeout(*controller);
    EXPECT_TRUE(controller->pendingSymbol().isEmpty());
    EXPECT_EQ(SymbolSwitchControllerPeer::retryTimer(*controller).timerId(), retryId);
    EXPECT_EQ(events, (QStringList{"unsubscribe:ETH-USD",
        "chart:BTC-USD||ETH-USD|Switch to ETH-USD timed out", "input:BTC-USD",
        "fail:ETH-USD|switch_timeout|Switch to ETH-USD timed out",
        "chart:BTC-USD||ETH-USD|Switch to ETH-USD timed out"}));
}

TEST_F(SymbolSwitchControllerTest, PendingSwitchRejectsNewRetrySchedule) {
    reconnectHeldSymbol();
    controller->subscriptionRefused("BTC-USD", 8, "Held cap");
    ASSERT_TRUE(controller->subscribeSymbol("ETH-USD"));
    events.clear();
    EXPECT_FALSE(SymbolSwitchControllerPeer::scheduleRetry(*controller, "Retry attempt"));
    EXPECT_EQ(controller->pendingSymbol(), "ETH-USD");
    EXPECT_FALSE(SymbolSwitchControllerPeer::retryTimer(*controller).isActive());
    EXPECT_TRUE(events.isEmpty());
}

TEST_F(SymbolSwitchControllerTest, ReconnectReacquiresHeldBeforeReplayingWaitingSelection) {
    holdInitialSymbol();
    connection(false);
    ASSERT_TRUE(controller->subscribeSymbol("ETH-USD"));
    events.clear();
    connection(true);
    EXPECT_EQ(controller->pendingSymbol(), "ETH-USD");
    EXPECT_TRUE(SymbolSwitchControllerPeer::switchTimer(*controller).isActive());
    EXPECT_EQ(events, (QStringList{"subscribe:BTC-USD", "chart:BTC-USD|ETH-USD||",
        "subscribe:ETH-USD", "chart:BTC-USD|ETH-USD||", "status:Switching to ETH-USD...",
        "chart:BTC-USD|ETH-USD||", "chart:BTC-USD|ETH-USD||", "chart:BTC-USD|ETH-USD||"}));
}

TEST_F(SymbolSwitchControllerTest, RefusedSwitchRetainsActiveLeaseAndLastRefusal) {
    holdInitialSymbol();
    ASSERT_TRUE(controller->subscribeSymbol("ETH-USD"));
    events.clear();
    controller->subscriptionRefused("ETH-USD", 8, "Replacement cap");
    EXPECT_TRUE(controller->subscribed());
    EXPECT_TRUE(controller->pendingSymbol().isEmpty());
    EXPECT_FALSE(SymbolSwitchControllerPeer::retryTimer(*controller).isActive());
    EXPECT_EQ(events, (QStringList{"input:BTC-USD", "chart:BTC-USD|||",
        "fail:ETH-USD|connection_cap|Replacement cap", "status:Replacement cap",
        "chart:BTC-USD||ETH-USD|Replacement cap"}));
    const auto refusal = controller->lastSubscriptionRefusal();
    ASSERT_TRUE(controller->subscribeSymbol("SOL-USD"));
    controller->subscriptionAcknowledged("SOL-USD");
    EXPECT_EQ(controller->lastSubscriptionRefusal(), refusal);
}

TEST_F(SymbolSwitchControllerTest, AbandonClearsPendingBeforeFailureAndAllowsFreshRequest) {
    holdInitialSymbol();
    ASSERT_TRUE(controller->subscribeSymbol("ETH-USD"));
    failed = [this] {
        EXPECT_TRUE(controller->pendingSymbol().isEmpty());
        EXPECT_TRUE(controller->subscribed());
        EXPECT_FALSE(SymbolSwitchControllerPeer::switchTimer(*controller).isActive());
    };
    SymbolSwitchControllerPeer::fireSwitchTimeout(*controller);
    failed = {};
    events.clear();
    ASSERT_TRUE(controller->subscribeSymbol("ETH-USD"));
    EXPECT_TRUE(events.contains("subscribe:ETH-USD"));
    EXPECT_TRUE(controller->failureSymbol().isEmpty());
    EXPECT_EQ(controller->pendingSymbol(), "ETH-USD");
    EXPECT_TRUE(SymbolSwitchControllerPeer::switchTimer(*controller).isActive());
}

TEST_F(SymbolSwitchControllerTest, RepeatedDisconnectedNotificationPreservesWaitingSelection) {
    ASSERT_TRUE(controller->subscribeSymbol("ETH-USD"));
    events.clear();
    connection(false);
    EXPECT_EQ(controller->pendingSymbol(), "ETH-USD");
    EXPECT_FALSE(SymbolSwitchControllerPeer::switchTimer(*controller).isActive());
    EXPECT_EQ(events, (QStringList{"chart:|ETH-USD||"}));
    events.clear();
    controller->serverConfigUpdated({"SOL-USD"});
    EXPECT_TRUE(events.isEmpty());
    connection(true);
    EXPECT_TRUE(events.contains("subscribe:ETH-USD"));
}

TEST_F(SymbolSwitchControllerTest, AutomaticAttemptIsNotRepeatedAfterTimeoutAndReconnect) {
    connection(true);
    SymbolSwitchControllerPeer::fireSwitchTimeout(*controller);
    connection(false);
    events.clear();
    connection(true);
    EXPECT_EQ(events, (QStringList{"chart:|||", "input:BTC-USD", "chart:|||"}));
    EXPECT_TRUE(controller->pendingSymbol().isEmpty());
    // AutomaticAttempted still accepts a new server default.
    controller->serverConfigUpdated({"ETH-USD"});
    EXPECT_TRUE(events.contains("subscribe:ETH-USD"));
}

TEST_F(SymbolSwitchControllerTest, HeldAcknowledgementKeepsReplacementAndItsDeadline) {
    reconnectHeldSymbol();
    ASSERT_TRUE(controller->subscribeSymbol("ETH-USD"));
    const int deadline = SymbolSwitchControllerPeer::switchTimer(*controller).timerId();
    events.clear();
    controller->subscriptionAcknowledged("BTC-USD");
    EXPECT_TRUE(controller->subscribed());
    EXPECT_EQ(controller->pendingSymbol(), "ETH-USD");
    EXPECT_EQ(SymbolSwitchControllerPeer::switchTimer(*controller).timerId(), deadline);
    EXPECT_EQ(events, (QStringList{"chart:BTC-USD|ETH-USD||", "history:BTC-USD",
                                  "chart:BTC-USD|ETH-USD||"}));
}

TEST_F(SymbolSwitchControllerTest, ReturningToActiveHeldSymbolCancelsReplacement) {
    holdInitialSymbol();
    ASSERT_TRUE(controller->subscribeSymbol("ETH-USD"));
    events.clear();
    ASSERT_TRUE(controller->subscribeSymbol("BTC-USD"));
    EXPECT_TRUE(controller->subscribed());
    EXPECT_TRUE(controller->pendingSymbol().isEmpty());
    EXPECT_FALSE(SymbolSwitchControllerPeer::switchTimer(*controller).isActive());
    EXPECT_EQ(events, (QStringList{"supersede", "clear", "unsubscribe:ETH-USD", "activate:BTC-USD",
        "complete:BTC-USD", "chart:BTC-USD|ETH-USD||", "chart:BTC-USD|||", "input:BTC-USD", "chart:BTC-USD|||"}));
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}

TEST_F(SymbolSwitchControllerTest, EquityReleasesBookAndDoesNotReconnectIt) {
    holdInitialSymbol();
    ASSERT_TRUE(controller->subscribeSymbol("EQ:AAPL"));
    EXPECT_EQ(current, "EQ:AAPL");
    EXPECT_TRUE(events.contains("unsubscribe:BTC-USD"));
    connection(false);
    connection(true);
    EXPECT_FALSE(events.contains("subscribe:EQ:AAPL"));
    EXPECT_FALSE(events.contains("subscribe:BTC-USD"));
    ASSERT_TRUE(controller->subscribeSymbol("ETH-USD"));
    controller->subscriptionAcknowledged("ETH-USD");
    EXPECT_EQ(current, "ETH-USD");
}

TEST_F(SymbolSwitchControllerTest, DelayedAckCannotConfirmADisconnectedOrRefusedLease) {
    holdInitialSymbol();
    connection(false);
    controller->subscriptionAcknowledged("BTC-USD");
    EXPECT_FALSE(controller->subscribed());
    connection(true);
    controller->subscriptionRefused("BTC-USD", 8, "Reacquisition refused");
    controller->subscriptionAcknowledged("BTC-USD");
    EXPECT_FALSE(controller->subscribed());
    EXPECT_FALSE(events.contains("history:BTC-USD"));
    ASSERT_TRUE(SymbolSwitchControllerPeer::retryTimer(*controller).isActive());
    SymbolSwitchControllerPeer::fireRetry(*controller);
    controller->subscriptionAcknowledged("BTC-USD");
    EXPECT_TRUE(controller->subscribed());
    EXPECT_EQ(events.count("history:BTC-USD"), 1);
}

TEST_F(SymbolSwitchControllerTest, RefusalOfTheActiveProductNeedsAFreshAcknowledgement) {
    holdInitialSymbol();
    ASSERT_TRUE(controller->confirmedMain("BTC-USD"));
    controller->subscriptionRefused(" btc-usd ", 8, "Active lease lost");
    EXPECT_FALSE(controller->subscribed());
    EXPECT_FALSE(controller->confirmedMain("BTC-USD"));
    controller->subscriptionAcknowledged("BTC-USD");
    EXPECT_FALSE(controller->subscribed());
    ASSERT_TRUE(SymbolSwitchControllerPeer::retryTimer(*controller).isActive());
    events.clear();
    SymbolSwitchControllerPeer::fireRetry(*controller);
    EXPECT_EQ(events.count("subscribe:BTC-USD"), 1);
    EXPECT_FALSE(controller->confirmedMain("BTC-USD"));
    controller->subscriptionAcknowledged("BTC-USD");
    EXPECT_TRUE(controller->confirmedMain("BTC-USD"));
    EXPECT_EQ(events.count("history:BTC-USD"), 1);
}
