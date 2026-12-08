#include "../include/orderbook.h"

#include <cassert>
#include <expected/expected.hpp>
#include <iterator>
#include <map>
#include <optional>
#include <unordered_map>
#include <utility>

namespace order_book_v1 {
OrderBook::OrderBook(std::ostream* log_dst) : log_(EventLog{log_dst}) {}

OrderBook::OrderBook(const OrderBook& other)
    : order_id_(other.order_id_), match_id_(other.match_id_), log_(other.log_) {
  for (const auto& [price, level] : other.bids_) {
    for (OrderNode* node = level.head; node != nullptr; node = node->next)
      AddOrderToBook(OrderSide::kBuy, &bids_, price,
                     node->value.ToOrder(other.RestingSide(node->value), price));
  }
  for (const auto& [price, level] : other.asks_) {
    for (OrderNode* node = level.head; node != nullptr; node = node->next)
      AddOrderToBook(OrderSide::kSell, &asks_, price,
                     node->value.ToOrder(other.RestingSide(node->value), price));
  }
}

OrderBook& OrderBook::operator=(const OrderBook& other) {
  if (this != &other) {
    OrderBook copy(other);
    *this = std::move(copy);
  }
  return *this;
}

OrderBook& OrderBook::operator=(OrderBook&& other) noexcept {
  using std::swap;
  swap(order_pool_, other.order_pool_);
  swap(bids_, other.bids_);
  swap(asks_, other.asks_);
  swap(order_id_, other.order_id_);
  swap(match_id_, other.match_id_);
  swap(order_id_index_, other.order_id_index_);
  swap(duplicate_sides_, other.duplicate_sides_);
  swap(log_, other.log_);
  return *this;
}

OrderSide OrderBook::RestingSide(const RestingOrder& order) const {
  if (duplicate_sides_) {
    auto it = duplicate_sides_->find(&order);
    if (it != duplicate_sides_->end()) return it->second;
  }
  auto it = order_id_index_->find(order.id);
  assert(it != order_id_index_->end());
  return it->first.side;
}

void OrderBook::EmitLimitOrderEvent(const Order& order) {
  if (log_.dst_stream() == nullptr) return;
  log_.AppendEvent(AddLimitOrderEvent{
      .creator_id = order.creator_id,
      .side = order.side,
      .qty = order.qty,
      .price = order.price,
      .tif = order.tif,
  });
}

void OrderBook::EmitMarketOrderEvent(const Order& order) {
  if (log_.dst_stream() == nullptr) return;
  log_.AppendEvent(AddMarketOrderEvent{
      .creator_id = order.creator_id,
      .side = order.side,
      .qty = order.qty,
  });
}

void OrderBook::EmitCancelEvent(OrderId id) {
  if (log_.dst_stream() == nullptr) return;
  log_.AppendEvent(CancelOrderEvent{.order_id = id});
}

Quantity OrderBook::DepthAt(OrderSide side, Price price) const {
  auto& book_side = side == OrderSide::kBuy ? bids_ : asks_;
  auto it = book_side.find(price);
  if (it == book_side.end()) return Quantity{0};
  return it->second.aggregate_qty;
}

std::optional<Price> OrderBook::BestBid() const {
  if (bids_.empty()) return std::nullopt;
  return bids_.rbegin()->first;
}

std::optional<Price> OrderBook::BestAsk() const {
  if (asks_.empty()) return std::nullopt;
  return asks_.begin()->first;
}

OrderNode* OrderBook::AllocateNode(const Order& order) {
  return std::pmr::polymorphic_allocator<OrderNode>{order_pool_.get()}
      .new_object<OrderNode>(OrderNode{nullptr, nullptr, RestingOrder{order}});
}

void OrderBook::DeallocateNode(OrderNode* node) {
  std::pmr::polymorphic_allocator<OrderNode>{order_pool_.get()}.delete_object(node);
}

void OrderBook::RemoveOrder(Level& level, OrderNode* node) {
  level.Unlink(node);
  if (duplicate_sides_) duplicate_sides_->erase(&node->value);
  DeallocateNode(node);
}

void OrderBook::AddOrderToBook(OrderSide, BookSide* book_side, Price value,
                               const Order& order) {
  if (!order_pool_) {
    order_pool_ = std::make_unique<OrderNodePool>();
    // Rebind empty moved-from maps instead of using their former owner's pool.
    bids_ = BookSide{BookSide::allocator_type{order_pool_.get()}};
    asks_ = BookSide{BookSide::allocator_type{order_pool_.get()}};
  }
  if (!order_id_index_)
    order_id_index_ = std::make_unique<OrderIndex>(order_pool_.get());
  auto [level_it, inserted] = book_side->try_emplace(value);

  Level& level = level_it->second;
  OrderNode* node = nullptr;
  try {
    node = AllocateNode(order);
    level.PushBack(node);
    auto [handle_it, indexed] = order_id_index_->emplace(
        IndexedOrderId{order.id, order.side},
        Handle{.level_it = level_it, .order_it = node});
    if (!indexed) {
      if (!duplicate_sides_) duplicate_sides_ = std::make_unique<DuplicateSides>();
      duplicate_sides_->emplace(&node->value, order.side);
    }
  } catch (...) {
    if (node != nullptr) {
      level.Unlink(node);
      DeallocateNode(node);
    }
    if (inserted) book_side->erase(level_it);
    throw;
  }
  level.aggregate_qty += order.qty;
}

// Fills against the front order in level, updates book and trade log
void OrderBook::Reduce(Level& level, Quantity& unfilled_qty, const Order& order,
                       Price price, std::vector<Trade>& trades) {
  RestingOrder& first_in_level = level.head->value;
  Quantity fill_amount =
      first_in_level.qty < unfilled_qty ? first_in_level.qty : unfilled_qty;

  first_in_level.qty -= fill_amount;
  level.aggregate_qty -= fill_amount;
  unfilled_qty -= fill_amount;

  trades.emplace_back(Trade{
      .maker_id = first_in_level.creator_id,
      .taker_id = order.creator_id,
      .match_id = MatchId{++match_id_},
      .order_id = order.id,
      .qty = fill_amount,
      .price = price,
  });

  if (first_in_level.qty == Quantity{0}) {
    auto* node = order_id_index_->at(first_in_level.id).order_it;
    order_id_index_->erase(first_in_level.id);
    RemoveOrder(level, node);
  }
}

template <bool IsMarket>
MatchResult OrderBook::Match(OrderSide side, const Order& order) {
  std::vector<Trade> trades{};
  std::optional<Order> unfilled{};

  BookSide* other_side = (side == OrderSide::kBuy) ? &asks_ : &bids_;

  Quantity unfilled_qty = order.qty;
  auto level_it = side == OrderSide::kBuy ? other_side->begin()
                                          : std::prev(other_side->end());

  while (unfilled_qty > Quantity{0}) {
    if (level_it == other_side->end() ||
        (!IsMarket && (side == OrderSide::kBuy
                            ? level_it->first > order.price.value()
                            : level_it->first < order.price.value()))) {
      unfilled = order;
      unfilled->qty = unfilled_qty;
      break;
    }

    Level& level = level_it->second;
    Reduce(level, unfilled_qty, order, level_it->first, trades);
    if (level.empty()) {
      if (side == OrderSide::kBuy) {
        level_it = other_side->erase(level_it);
      } else {
        auto exhausted = level_it;
        level_it = level_it == other_side->begin() ? other_side->end()
                                                  : std::prev(level_it);
        other_side->erase(exhausted);
      }
    }
  }

  return MatchResult{.trades = std::move(trades),
                     .unfilled = unfilled,
                     .filled_all = unfilled_qty == Quantity{0}};
}

AddResult OrderBook::AddMarket(UserId user_id, OrderSide side, Quantity qty) {
  if (qty == Quantity{0}) {
    return tl::unexpected<RejectReason>(RejectReason::kBadQty);
  }

  auto const& order = Order{.id = OrderId{++order_id_},
                            .creator_id = user_id,
                            .side = side,
                            .qty = qty,
                            .price = std::nullopt,
                            .tif = std::nullopt};
  auto best_value = (side == OrderSide::kBuy) ? BestAsk() : BestBid();
  if (!best_value.has_value()) {
    EmitMarketOrderEvent(order);
    return tl::unexpected<RejectReason>(RejectReason::kEmptyBookForMarket);
  }

  MatchResult cross_match{};
  if (side == OrderSide::kBuy || side == OrderSide::kSell) {
    cross_match = Match<true>(side, order);
  }

  if (cross_match.unfilled.has_value()) {
    EmitMarketOrderEvent(order);
    return AddResultPayload{
        .order_id = order.id,
        .status = OrderStatus::kPartialFill,
        .immediate_trades = std::move(cross_match.trades),
        .remaining_qty = cross_match.unfilled->qty,
    };
  } else if (cross_match.filled_all) {
    EmitMarketOrderEvent(order);
    return AddResultPayload{
        .order_id = order.id,
        .status = OrderStatus::kImmediateFill,
        .immediate_trades = std::move(cross_match.trades),
        .remaining_qty = Quantity{0},
    };
  }

#ifndef NDEBUG
  Verify();
#endif

  EmitMarketOrderEvent(order);
  return tl::unexpected<RejectReason>(RejectReason::kEmptyBookForMarket);
}

AddResult OrderBook::AddLimit(UserId user_id, OrderSide side, Price price,
                              Quantity qty, TimeInForce tif) {
  if (qty == Quantity{0}) {
    return tl::unexpected<RejectReason>(RejectReason::kBadQty);
  }
  if (price == Price{0}) {
    return tl::unexpected<RejectReason>(RejectReason::kBadPrice);
  }

  auto const& order = Order{
      .id = OrderId{++order_id_},
      .creator_id = user_id,
      .side = side,
      .qty = qty,
      .price = price,
      .tif = tif,
  };

  auto* book_side = (side == OrderSide::kBuy) ? &bids_ : &asks_;
  auto best_value = (side == OrderSide::kBuy) ? BestAsk() : BestBid();

  MatchResult cross_match{};
  if (side == OrderSide::kBuy && best_value.has_value() &&
      order.price >= best_value.value()) {
    cross_match = Match<false>(side, order);
  } else if (side == OrderSide::kSell && best_value.has_value() &&
             order.price <= best_value.value()) {
    cross_match = Match<false>(side, order);
  }

  bool discard_remainder = tif == TimeInForce::kImmediateOrCancel;
  if (cross_match.unfilled.has_value()) {
    if (!discard_remainder) {
      AddOrderToBook(side, book_side, price, cross_match.unfilled.value());
    }
    EmitLimitOrderEvent(order);
    return AddResultPayload{
        .order_id = order.id,
        .status = OrderStatus::kPartialFill,
        .immediate_trades = std::move(cross_match.trades),
        .remaining_qty =
            discard_remainder ? Quantity{0} : cross_match.unfilled->qty,
    };
  } else if (cross_match.filled_all) {
    EmitLimitOrderEvent(order);
    return AddResultPayload{
        .order_id = order.id,
        .status = OrderStatus::kImmediateFill,
        .immediate_trades = std::move(cross_match.trades),
        .remaining_qty = Quantity{0},
    };
  }

  if (!discard_remainder) {
    AddOrderToBook(side, book_side, price, order);
  }

#ifndef NDEBUG
  Verify();
#endif

  EmitLimitOrderEvent(order);
  return AddResultPayload{
      .order_id = order.id,
      .status = OrderStatus::kAwaitingFill,
      .immediate_trades = std::vector<Trade>{},
      .remaining_qty = discard_remainder ? Quantity{0} : Quantity{order.qty},
  };
}

bool OrderBook::Cancel(OrderId id) {
  EmitCancelEvent(id);
  if (!order_id_index_) return false;
  auto handle_it = order_id_index_->find(id);
  if (handle_it == order_id_index_->end()) {
    return false;
  }
  Handle& handle = handle_it->second;
  auto level_it = handle.level_it;
  Level& level = level_it->second;

  const OrderSide side = handle_it->first.side;
  level.aggregate_qty -= handle.order_it->value.qty;
  RemoveOrder(level, handle.order_it);
  if (level.empty()) {
    BookSide* book_side = (side == OrderSide::kBuy) ? &bids_ : &asks_;
    book_side->erase(level_it);
  }
  order_id_index_->erase(handle_it);
#ifndef NDEBUG
  Verify();
#endif

  return true;
}

FixedWidth OrderBook::ToHash() {
  BookSide const& bids = bids_;
  BookSide const& asks = asks_;
  FixedWidth seed = HASH_SEED;

  for (const auto& [price, level] : bids) {
    for (OrderNode* node = level.head; node != nullptr; node = node->next) {
      HashOrder(seed, node->value.ToOrder(RestingSide(node->value), price));
    }
    HashCombine(seed, level.aggregate_qty.v);
  }
  for (const auto& [price, level] : asks) {
    for (OrderNode* node = level.head; node != nullptr; node = node->next) {
      HashOrder(seed, node->value.ToOrder(RestingSide(node->value), price));
    }
    HashCombine(seed, level.aggregate_qty.v);
  }

  return seed;
}

#ifndef NDEBUG
void VerifyAggregateQtyPerLevel(const BookSide& book_side) {
  for (auto const& [price, level] : book_side) {
    Quantity level_qty_sum{};

    OrderNode* previous = nullptr;
    for (OrderNode* node = level.head; node != nullptr; node = node->next) {
      assert(node->prev == previous);
      previous = node;
      level_qty_sum += node->value.qty;
    }

    assert(previous == level.tail);
    assert(level.aggregate_qty == level_qty_sum);
    assert(!level.empty());
  }
}

void VerifyNoEmptyLevelsOrEmptyOrders(const BookSide& book_side) {
  for (auto const& [price, level] : book_side) {
    assert(!level.empty());

    for (OrderNode* node = level.head; node != nullptr; node = node->next) {
      assert(node->value.qty != Quantity{0});
    }
  }
}

void OrderBook::Verify() const {
  VerifyAggregateQtyPerLevel(bids_);
  VerifyAggregateQtyPerLevel(asks_);

  VerifyNoEmptyLevelsOrEmptyOrders(bids_);
  VerifyNoEmptyLevelsOrEmptyOrders(asks_);
}
#endif
}  // namespace order_book_v1
