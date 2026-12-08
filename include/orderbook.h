#ifndef INCLUDE_ORDERBOOK_H_
#define INCLUDE_ORDERBOOK_H_

#include <cstdint>
#include <expected/expected.hpp>
#include <iostream>
#include <map>
#include <memory>
#include <memory_resource>
#include <optional>
#include <ostream>
#include <stdexcept>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "event_log.h"
#include "hash.h"
#include "order.h"
#include "order_node_pool.h"
#include "trade.h"
#include "types.h"

namespace order_book_v1 {
// Price lives on the level; side occupies padding in the order-index key.
struct RestingOrder {
  OrderId id;
  UserId creator_id;
  Quantity qty;
  TimeInForce tif;

  explicit RestingOrder(const Order& order)
      : id(order.id), creator_id(order.creator_id), qty(order.qty),
        tif(order.tif.value()) {}

  Order ToOrder(OrderSide order_side, Price order_price) const {
    return Order{.id = id, .creator_id = creator_id, .side = order_side,
                 .qty = qty, .price = order_price, .tif = tif};
  }
};

// Nodes are pool-owned and trivially destructible; the Level never owns node
// storage, so a book destructor only needs to free the pool's raw backing.
struct OrderNode {
  OrderNode* prev;
  OrderNode* next;
  RestingOrder value;
};
static_assert(std::is_trivially_destructible_v<OrderNode>);

// Intrusive doubly linked FIFO. Non-owning: keeps only head/tail pointers, no
// sentinel, size or allocator pointer, so the map node stays compact.
struct Level {
  Quantity aggregate_qty{};
  OrderNode* head = nullptr;
  OrderNode* tail = nullptr;

  bool empty() const { return head == nullptr; }

  void PushBack(OrderNode* node) {
    node->prev = tail;
    node->next = nullptr;
    if (tail != nullptr) {
      tail->next = node;
    } else {
      head = node;
    }
    tail = node;
  }

  void Unlink(OrderNode* node) {
    if (node->prev != nullptr) {
      node->prev->next = node->next;
    } else {
      head = node->next;
    }
    if (node->next != nullptr) {
      node->next->prev = node->prev;
    } else {
      tail = node->prev;
    }
  }
};

using BookSide = std::map<Price, Level, std::less<Price>,
                          NodeAllocator<std::pair<const Price, Level>>>;

struct Handle {
  using SideMap = BookSide;
  SideMap::iterator level_it;
  OrderNode* order_it;
};

enum class RejectReason : uint8_t {
  kBadPrice = 0,
  kBadQty,
  kOverflow,  // NOTE: Currently unused
  kEmptyBookForMarket,
};

struct AddResultPayload {
  OrderId order_id;
  OrderStatus status;
  std::vector<Trade> immediate_trades;
  Quantity remaining_qty;
};

using AddResult = tl::expected<AddResultPayload, RejectReason>;

struct MatchResult {
  std::vector<Trade> trades;
  std::optional<Order> unfilled;
  bool filled_all;
};

class OrderBook {
 public:
  OrderBook(std::ostream* log_dst = nullptr);
  OrderBook(const OrderBook& other);
  OrderBook& operator=(const OrderBook& other);
  OrderBook(OrderBook&& other) noexcept = default;
  OrderBook& operator=(OrderBook&& other) noexcept;

  // Postconditions: FIFO preserved, empty levels removed, no crossed book
  AddResult AddLimit(UserId user_id, OrderSide side, Price price, Quantity qty,
                     TimeInForce tif);
  // Postconditions: FIFO preserved, empty levels removed, no crossed book
  AddResult AddMarket(UserId user_id, OrderSide side, Quantity qty);

  // Cancelling an order is O(1) because the location of every order is stored
  // in the order_id_index_ class data member as a Handle. Cancelling an order
  // will not require shifting any elements because std::list is being used to
  // store orders.
  bool Cancel(OrderId order_id);

  std::optional<Price> BestBid() const;
  std::optional<Price> BestAsk() const;

  Quantity DepthAt(OrderSide side, Price price) const;
  FixedWidth ToHash();

  friend std::ostream& operator<<(std::ostream& os, const OrderBook& book) {
    os << "Book:";
    if (book.bids_.empty() && book.asks_.empty()) {
      os << "\t(empty)\n";
      return os;
    }

    if (!book.bids_.empty()) {
      os << "\n[bids]\n";
      for (const auto& [price, level] : book.bids_) {
        os << price.v << ":\t";
        for (OrderNode* node = level.head; node != nullptr; node = node->next) {
          os << "B" << node->value.id.v << "(" << node->value.qty.v << "), ";
        }
        os << "\n";
      }
    } else {
      os << "\n";
    }

    if (!book.asks_.empty()) {
      os << "[asks]\n";
      for (const auto& [price, level] : book.asks_) {
        os << price.v << ":\t";
        for (OrderNode* node = level.head; node != nullptr; node = node->next) {
          os << "A" << node->value.id.v << "(" << node->value.qty.v << "), ";
        }
        os << "\n";
      }
    }

    return os;
  };

 private:
  // Declared before the books so their nodes are destroyed first.
  std::unique_ptr<OrderNodePool> order_pool_;
  BookSide bids_;
  BookSide asks_;

  uint32_t order_id_ = 0;
  uint32_t match_id_ = 0;

  // Key is ID-only; side is stored metadata. `occupied` shares the key's tail
  // padding, so an empty slot is distinct from the valid ID 0.
  struct IndexedOrderId {
    OrderId id;
    OrderSide side = OrderSide::kBuy;
    bool occupied = false;
    IndexedOrderId() = default;
    IndexedOrderId(OrderId value, OrderSide order_side = OrderSide::kBuy)
        : id(value), side(order_side), occupied(true) {}
    bool operator==(const IndexedOrderId& other) const { return id == other.id; }
  };

  // Robin Hood probing permits early failed lookups and bounded backward shifts.
  // Derive probe distances from each key instead of enlarging the slots.
  class OrderIndex {
   public:
    struct Entry {
      IndexedOrderId first;
      Handle second;
    };
    using iterator = Entry*;

    explicit OrderIndex(std::pmr::memory_resource* resource)
        : resource_(resource), table_(resource) {}

    iterator end() const noexcept { return nullptr; }

    iterator find(OrderId id) noexcept {
      if (table_.empty()) return nullptr;
      const size_t mask = table_.size() - 1;
      size_t slot = Hash(id) & mask;
      size_t dist = 0;
      while (table_[slot].first.occupied) {
        if (table_[slot].first.id == id) return &table_[slot];
        // Robin Hood ordering: once our probe distance exceeds the resident's,
        // `id` cannot lie further along this cluster.
        if (dist > ProbeDistance(table_[slot], slot, mask)) return nullptr;
        slot = (slot + 1) & mask;
        ++dist;
      }
      return nullptr;
    }

    Handle& at(OrderId id) {
      iterator it = find(id);
      if (it == nullptr) throw std::out_of_range("missing resting-order handle");
      return it->second;
    }

    std::pair<iterator, bool> emplace(IndexedOrderId key, Handle handle) {
      if (table_.empty() || (count_ + 1) * 4 > table_.size() * 3) Grow();
      auto [it, inserted] = Insert(table_, key, handle);
      if (inserted) ++count_;
      return {it, inserted};
    }

    void erase(OrderId id) {
      iterator it = find(id);
      if (it != nullptr) erase(it);
    }

    void erase(iterator it) {
      const size_t mask = table_.size() - 1;
      size_t hole = static_cast<size_t>(it - table_.data());
      size_t probe = (hole + 1) & mask;
      // Shift following residents back while they are not already at home; a
      // resident at its home (distance 0) ends the cluster.
      while (table_[probe].first.occupied &&
             ProbeDistance(table_[probe], probe, mask) > 0) {
        table_[hole] = table_[probe];
        hole = probe;
        probe = (probe + 1) & mask;
      }
      table_[hole].first.occupied = false;
      --count_;
    }

   private:
    // Golden-ratio multiplier: odd, so it permutes power-of-two low bits and
    // spreads consecutive monotonic IDs instead of clustering them.
    static size_t Hash(OrderId id) noexcept {
      return static_cast<size_t>(id.v * 2654435769u);
    }
    static size_t Distance(size_t from, size_t to, size_t mask) noexcept {
      return (to - from) & mask;
    }
    static size_t ProbeDistance(const Entry& entry, size_t slot,
                                size_t mask) noexcept {
      return Distance(Hash(entry.first.id) & mask, slot, mask);
    }
    // Rehash shares non-allocating insertion; remember the original key's slot
    // while displaced residents continue probing.
    static std::pair<iterator, bool> Insert(std::pmr::vector<Entry>& table,
                                           IndexedOrderId key,
                                           Handle handle) noexcept {
      const size_t mask = table.size() - 1;
      size_t slot = Hash(key.id) & mask;
      size_t dist = 0;
      Entry carried{key, handle};
      iterator inserted = nullptr;
      while (true) {
        if (!table[slot].first.occupied) {
          table[slot] = carried;
          if (inserted == nullptr) inserted = &table[slot];
          return {inserted, true};
        }
        if (table[slot].first.id == key.id) return {&table[slot], false};
        const size_t resident = ProbeDistance(table[slot], slot, mask);
        if (dist > resident) {
          std::swap(carried, table[slot]);
          if (inserted == nullptr) inserted = &table[slot];
          dist = resident;
        }
        slot = (slot + 1) & mask;
        ++dist;
      }
    }
    // Allocate the replacement table before touching the old one, then insert
    // only non-throwing key/Handle data, so bad_alloc leaves the table intact.
    void Grow() {
      const size_t new_size = table_.empty() ? 8 : table_.size() * 2;
      std::pmr::vector<Entry> replacement(resource_);
      replacement.resize(new_size);
      for (const Entry& entry : table_) {
        if (!entry.first.occupied) continue;
        Insert(replacement, entry.first, entry.second);
      }
      table_.swap(replacement);
    }

    std::pmr::memory_resource* resource_;
    std::pmr::vector<Entry> table_;
    size_t count_ = 0;
  };
  static_assert(std::is_nothrow_copy_assignable_v<OrderIndex::Entry> &&
                std::is_nothrow_copy_constructible_v<OrderIndex::Entry> &&
                std::is_nothrow_swappable_v<OrderIndex::Entry>);
  std::unique_ptr<OrderIndex> order_id_index_;
  // Wrapped IDs can coexist; their side cannot live in the ID-only index.
  using DuplicateSides = std::unordered_map<const RestingOrder*, OrderSide>;
  std::unique_ptr<DuplicateSides> duplicate_sides_;
  OrderSide RestingSide(const RestingOrder& order) const;

  template <bool IsMarket>
  MatchResult Match(OrderSide side, const Order& order);
  void Reduce(Level& level, Quantity& unfilled_qty, const Order& order,
              Price price, std::vector<Trade>& trades);
  void AddOrderToBook(OrderSide side, BookSide* book_side, Price value,
                      const Order& order);
  OrderNode* AllocateNode(const Order& order);
  void DeallocateNode(OrderNode* node);
  // Index erasure stays with the caller's existing lookup/iterator.
  void RemoveOrder(Level& level, OrderNode* node);
  void EmitLimitOrderEvent(const Order& order);
  void EmitMarketOrderEvent(const Order& order);
  void EmitCancelEvent(OrderId order);

  EventLog log_;

#ifndef NDEBUG
  // Only provided in debug builds. Used to verify invariants.
  void Verify() const;
#endif
};
}  // namespace order_book_v1

#endif
