#ifndef TRADEDATA_H
#define TRADEDATA_H

#include <chrono>
#include <string>
#include <vector>
#include <span>
#include <cstdint>
#include <mutex>
#include <utility>
#include <limits>

enum class AggressorSide {
    Buy,
    Sell,
    Unknown
};

struct Trade {
    std::chrono::system_clock::time_point timestamp;
    std::string product_id;
    std::string trade_id;
    AggressorSide side;
    double price;
    double size;
    // Journal-only evidence. system_clock may round to microseconds.
    uint32_t subMsNs = UINT32_MAX;
};

struct OrderBookLevel {
    double price;
    double size;
};

struct OrderBook {
    std::string product_id;
    std::chrono::system_clock::time_point timestamp;

    std::vector<OrderBookLevel> bids;
    std::vector<OrderBookLevel> asks;
};

// Coinbase: subscribe "level2", receive on "l2_data"; new_quantity is absolute size, 0 = remove level.
struct BookDelta {
    uint32_t idx;
    float qty;
    bool isBid;
};

struct BookLevelUpdate {
    bool isBid;
    double price;
    double quantity;
};

class LiveOrderBook {
public:
    struct LevelsSnapshot {
        double tickSize = 0.0;
        uint64_t version = 0;
        std::vector<OrderBookLevel> bids, asks;
    };
    LevelsSnapshot snapshotLevels() const;
    uint64_t stateVersion() const { std::lock_guard<std::mutex> lock(m_mutex); return m_stateVersion; }
    // Advances on every initialize() and clear(): a resnapshot of the same replica is a new series.
    uint64_t epoch() const { std::lock_guard<std::mutex> lock(m_mutex); return m_epoch; }
    static size_t bucketIndex(double price, double minPrice, double tickSize) {
        // Decimal quote/tick multiples can land just below an integer in binary64.
        return static_cast<size_t>((price - minPrice) / tickSize + 1e-8);
    }
    LiveOrderBook() = default;
    explicit LiveOrderBook(const std::string& product_id) : m_productId(product_id) {}

    void initialize(double min_price, double max_price, double tick_size);
    // Empty and unconfigured (tick 0: updates are dropped) until the next initialize:
    // a re-subscription's levels must not land on a book that stopped updating.
    void clear();
    void applyUpdates(std::span<const BookLevelUpdate> updates,
                      std::chrono::system_clock::time_point exchange_timestamp,
                      std::vector<BookDelta>* outDeltas);

    const std::vector<double>& getBids() const { return m_bids; }
    const std::vector<double>& getAsks() const { return m_asks; }
    size_t getBidCount() const;
    size_t getAskCount() const;
    double getBidVolume() const;
    double getAskVolume() const;
    bool isEmpty() const;

    double getMinPrice() const { return m_min_price; }
    double getMaxPrice() const { return m_max_price; }
    double getTickSize() const { return m_tick_size; }

    inline double index_to_price(size_t index) const {
        return m_min_price + (index * m_tick_size);
    }

    void setProductId(const std::string& productId) { m_productId = productId; }
    std::string getProductId() const { return m_productId; }
    std::chrono::system_clock::time_point getLastUpdate() const { return m_lastUpdate; }

    struct DenseBookSnapshotView {
        double minPrice = 0.0;
        double tickSize = 1.0;
        std::chrono::system_clock::time_point timestamp;
        std::span<const std::pair<uint32_t, double>> bidLevels; // (index, quantity)
        std::span<const std::pair<uint32_t, double>> askLevels; // (index, quantity)
        bool scanLimited = false;
        double maxPrice = 0.0;
        // What the capture knows (captured or known empty), in book indices: bids
        // [bidKnownLo, slotCount), asks [0, askKnownEnd). The whole band for a side that was
        // scanned to the end or has no set slot left; a side that stopped at maxPerSide
        // with set slots left (capped) is known down/up to its last captured level, and
        // a word-budget stop to the last scanned word.
        size_t slotCount = 0, bidKnownLo = 0, askKnownEnd = 0;
        bool bidCapped = false, askCapped = false;
    };

    DenseBookSnapshotView captureDenseNonZero(
        std::vector<std::pair<uint32_t, double>>& bidBuffer,
        std::vector<std::pair<uint32_t, double>>& askBuffer,
        size_t maxPerSide, size_t maxScanWordsPerSide = std::numeric_limits<size_t>::max()) const;

    // Sum of the positive finite sizes in slots [lo, hi] of one side (clamped to the band).
    // Exact per-block sums of SumBlockSlots slots are cached and recomputed only after a
    // change inside that block, so a wide range costs its edges plus one read per block.
    // slotReads (optional) receives the slot reads this call made.
    static constexpr size_t SumBlockSlots = 64;
    double sumRange(bool bid, size_t lo, size_t hi, size_t* slotReads = nullptr) const;

    void accumulateRange(double minPrice,
                         double maxPrice,
                         double rowTickSize,
                         std::vector<double>& rowValues,
                         double* bestBid,
                         double* bestAsk) const;

    // Aggregate bids/asks separately into fixed-size rows (thread-safe).
    void accumulateRangeSplit(double minPrice,
                              double maxPrice,
                              double rowTickSize,
                              std::vector<double>& bidRows,
                              std::vector<double>& askRows,
                              double* bestBid,
                              double* bestAsk) const;

private:
    inline size_t price_to_index(double price) const {
        return bucketIndex(price, m_min_price, m_tick_size);
    }

    bool applyLevelLocked(bool isBid,
                           double price,
                           double quantity,
                           std::vector<BookDelta>* outDeltas);

    std::string m_productId;

    // Vectors for O(1) price level management
    std::vector<double> m_bids;
    std::vector<double> m_asks;
    // Preallocated occupancy words keep top-level reads independent of dense band width.
    std::vector<uint64_t> m_bidPresent;
    std::vector<uint64_t> m_askPresent;
    // sumRange cache: per-block sums and a changed flag per block (set on every level change).
    mutable std::vector<double> m_bidBlockSum, m_askBlockSum;
    mutable std::vector<uint8_t> m_bidBlockDirty, m_askBlockDirty;

    // Book structure configuration
    double m_min_price = 0.0;
    double m_max_price = 0.0;
    double m_tick_size = 0.0;
    uint64_t m_stateVersion = 0; // protected by m_mutex; advances on reset and changed batch
    uint64_t m_epoch = 0;        // protected by m_mutex; advances on initialize and clear

    size_t m_nonZeroBidCount = 0;
    size_t m_nonZeroAskCount = 0;
    size_t m_bestBidIndex = 0; // slotCount when empty
    size_t m_bestAskIndex = 0; // slotCount when empty
    double m_totalBidVolume = 0.0;
    double m_totalAskVolume = 0.0;

    std::chrono::system_clock::time_point m_lastUpdate;
    mutable std::mutex m_mutex;
};

#include <QMetaType>
Q_DECLARE_METATYPE(Trade)
Q_DECLARE_METATYPE(BookDelta)
Q_DECLARE_METATYPE(std::vector<BookDelta>)
Q_DECLARE_METATYPE(BookLevelUpdate)
Q_DECLARE_METATYPE(std::vector<BookLevelUpdate>)

#endif // TRADEDATA_H 
