#include "orderbook_test.h"

#include <cstring>

namespace order_book_v1 {
TEST_F(OrderBookTest, AddLimitRestSingleBuy) {
  // Arrange
  auto result = AddLimitOk(UserId{0}, OrderSide::kBuy, Price{1}, Quantity{5},
                           TimeInForce::kGoodTillCancel);

  // Assert
  EXPECT_EQ(result->status, OrderStatus::kAwaitingFill);
  EXPECT_EQ(ob_.DepthAt(OrderSide::kSell, Price{1}), Quantity{0});
  EXPECT_EQ(ob_.DepthAt(OrderSide::kBuy, Price{1}), Quantity{5});
}

TEST_F(OrderBookTest, AddLimitIncrementOrderId) {
  // Arrange
  auto result1 = AddLimitOk(UserId{0}, OrderSide::kBuy, Price{1}, Quantity{5},
                            TimeInForce::kGoodTillCancel);
  auto result2 = AddLimitOk(UserId{0}, OrderSide::kBuy, Price{1}, Quantity{5},
                            TimeInForce::kGoodTillCancel);

  // Assert
  EXPECT_EQ(result1->order_id, OrderId{1});
  EXPECT_EQ(result2->order_id, OrderId{2});
}

TEST_F(OrderBookTest, AddLimitRestMultipleBuySell) {
  // Arrange
  ArrangeBidLevels({{Price{1}, Quantity{5}}, {Price{1}, Quantity{5}}});
  ArrangeAskLevels({{Price{10}, Quantity{5}}});

  // Assert
  EXPECT_EQ(ob_.DepthAt(OrderSide::kSell, Price{1}), Quantity{0});
  EXPECT_EQ(ob_.DepthAt(OrderSide::kSell, Price{10}), Quantity{5});
  EXPECT_EQ(ob_.DepthAt(OrderSide::kBuy, Price{1}), Quantity{10});
}
TEST(OrderBook, PoolSurvivesMovesAndCopies) {
  auto add = [](OrderBook& book, uint32_t user, OrderSide side, uint32_t price) {
    return book.AddLimit(UserId{user}, side, Price{price}, Quantity{1},
                         TimeInForce::kGoodTillCancel);
  };
  OrderBook source;
  auto first = add(source, 1, OrderSide::kBuy, 10);
  auto second = add(source, 2, OrderSide::kBuy, 10);
  auto ask = add(source, 3, OrderSide::kSell, 20);
  ASSERT_TRUE(first && second && ask);

  OrderBook copy(source);
  EXPECT_TRUE(copy.Cancel(second->order_id));
  EXPECT_EQ(source.DepthAt(OrderSide::kBuy, Price{10}), Quantity{2});
  OrderBook assigned;
  ASSERT_TRUE(add(assigned, 4, OrderSide::kSell, 30));
  assigned = source;
  EXPECT_TRUE(assigned.Cancel(ask->order_id));
  EXPECT_EQ(source.DepthAt(OrderSide::kSell, Price{20}), Quantity{1});

  OrderBook moved(std::move(source));
  auto reused = add(source, 5, OrderSide::kBuy, 5);
  ASSERT_TRUE(reused);
  EXPECT_TRUE(source.Cancel(reused->order_id));
  OrderBook destination;
  auto old = add(destination, 6, OrderSide::kSell, 30);
  ASSERT_TRUE(old);
  destination = std::move(moved);
  EXPECT_TRUE(moved.Cancel(old->order_id));
  ASSERT_TRUE(add(moved, 7, OrderSide::kBuy, 1));
  EXPECT_TRUE(destination.Cancel(ask->order_id));
  auto trade = destination.AddMarket(UserId{8}, OrderSide::kSell, Quantity{1});
  ASSERT_TRUE(trade);
  ASSERT_EQ(trade->immediate_trades.size(), 1u);
  EXPECT_EQ(trade->immediate_trades[0].maker_id, UserId{1});
  EXPECT_TRUE(destination.Cancel(second->order_id));
}

TEST(OrderBook, PoolOutlivesSourceBook) {
  OrderBook moved;
  OrderBook copied;
  OrderId id{};
  {
    OrderBook source;
    auto order = source.AddLimit(UserId{1}, OrderSide::kBuy, Price{10},
                                 Quantity{1}, TimeInForce::kGoodTillCancel);
    ASSERT_TRUE(order);
    id = order->order_id;
    copied = source;
    moved = std::move(source);
  }
  EXPECT_TRUE(moved.Cancel(id));
  EXPECT_TRUE(copied.Cancel(id));
}
TEST(OrderBook, ReusedMovedFromBookOutlivesDestination) {
  OrderBook source;
  ASSERT_TRUE(source.AddLimit(UserId{1}, OrderSide::kBuy, Price{10}, Quantity{1},
                              TimeInForce::kGoodTillCancel));
  OrderId reused_id{};
  {
    OrderBook destination(std::move(source));
    auto reused = source.AddLimit(UserId{2}, OrderSide::kSell, Price{20}, Quantity{1},
                                  TimeInForce::kGoodTillCancel);
    ASSERT_TRUE(reused);
    reused_id = reused->order_id;
  }
  EXPECT_EQ(source.DepthAt(OrderSide::kSell, Price{20}), Quantity{1});
  EXPECT_TRUE(source.Cancel(reused_id));
  EXPECT_FALSE(source.BestAsk());
}

TEST(OrderBook, MixedSideValuesAtOnePricePreserveHash) {
  OrderBook book;
  FixedWidth expected = HASH_SEED;
  for (uint32_t i = 0; i < 2; ++i) {
    const auto side = i == 0 ? OrderSide::kSell : static_cast<OrderSide>(7);
    auto result = book.AddLimit(UserId{i + 1}, side, Price{20}, Quantity{3},
                                TimeInForce::kGoodTillCancel);
    ASSERT_TRUE(result);
    HashOrder(expected, Order{.id = result->order_id, .creator_id = UserId{i + 1},
                             .side = side, .qty = Quantity{3}, .price = Price{20},
                             .tif = TimeInForce::kGoodTillCancel});
  }
  HashCombine(expected, 6);
  EXPECT_EQ(book.ToHash(), expected);
  OrderBook copy(book);
  EXPECT_EQ(copy.ToHash(), expected);
}

TEST(OrderBook, RestingStorageIsCompact) {
  static_assert(sizeof(RestingOrder) == 16);
  static_assert(sizeof(Level) == 24);
  static_assert(sizeof(OrderNode) == 32);
  static_assert(sizeof(Handle) == 16);
}

namespace {
// Resting orders 1,2,3 (qty 1 each) at one price; cancel one, then drain two.
void ExpectFifoAfterCancel(OrderSide side, size_t cancel_index) {
  OrderBook book;
  const Price price = side == OrderSide::kBuy ? Price{10} : Price{20};
  std::vector<OrderId> ids;
  for (uint32_t user = 1; user <= 3; ++user) {
    auto result = book.AddLimit(UserId{user}, side, price, Quantity{1},
                                TimeInForce::kGoodTillCancel);
    ASSERT_TRUE(result);
    ids.push_back(result->order_id);
  }
  ASSERT_TRUE(book.Cancel(ids[cancel_index]));

  const OrderSide taker =
      side == OrderSide::kBuy ? OrderSide::kSell : OrderSide::kBuy;
  auto drained = book.AddMarket(UserId{9}, taker, Quantity{2});
  ASSERT_TRUE(drained);
  ASSERT_EQ(drained->immediate_trades.size(), 2u);
  std::vector<uint32_t> expected;
  for (uint32_t user = 1; user <= 3; ++user) {
    if (user - 1 != cancel_index) expected.push_back(user);
  }
  EXPECT_EQ(drained->immediate_trades[0].maker_id, UserId{expected[0]});
  EXPECT_EQ(drained->immediate_trades[1].maker_id, UserId{expected[1]});
}
}  // namespace

TEST(OrderBook, FifoUnlinkHeadMiddleTailBothSides) {
  for (uint32_t side = 0; side < 2; ++side) {
    for (size_t cancel_index = 0; cancel_index < 3; ++cancel_index) {
      ExpectFifoAfterCancel(static_cast<OrderSide>(side), cancel_index);
    }
  }
}

TEST(OrderBook, CopyReconstructsSideOnBothSides) {
  OrderBook source;
  auto bid = source.AddLimit(UserId{1}, OrderSide::kBuy, Price{10}, Quantity{2},
                             TimeInForce::kGoodTillCancel);
  auto ask = source.AddLimit(UserId{2}, OrderSide::kSell, Price{20}, Quantity{3},
                             TimeInForce::kGoodTillCancel);
  ASSERT_TRUE(bid && ask);

  OrderBook copy(source);
  EXPECT_EQ(copy.ToHash(), source.ToHash());
  EXPECT_TRUE(copy.Cancel(bid->order_id));
  EXPECT_EQ(copy.DepthAt(OrderSide::kBuy, Price{10}), Quantity{0});
  EXPECT_EQ(copy.DepthAt(OrderSide::kSell, Price{20}), Quantity{3});
  EXPECT_TRUE(copy.Cancel(ask->order_id));
  EXPECT_EQ(copy.DepthAt(OrderSide::kSell, Price{20}), Quantity{0});
  EXPECT_EQ(source.DepthAt(OrderSide::kBuy, Price{10}), Quantity{2});
  EXPECT_EQ(source.DepthAt(OrderSide::kSell, Price{20}), Quantity{3});
}

TEST(OrderBook, CancelUsesIndexedSideOnBothSides) {
  OrderBook book;
  auto bid = book.AddLimit(UserId{1}, OrderSide::kBuy, Price{10}, Quantity{2},
                           TimeInForce::kGoodTillCancel);
  auto ask = book.AddLimit(UserId{2}, OrderSide::kSell, Price{20}, Quantity{3},
                           TimeInForce::kGoodTillCancel);
  ASSERT_TRUE(bid && ask);

  EXPECT_TRUE(book.Cancel(bid->order_id));
  EXPECT_FALSE(book.BestBid());
  EXPECT_EQ(book.BestAsk(), Price{20});
  EXPECT_TRUE(book.Cancel(ask->order_id));
  EXPECT_FALSE(book.BestAsk());
}

TEST(OrderBook, HashDistinguishesSide) {
  OrderBook bid_book;
  ASSERT_TRUE(bid_book.AddLimit(UserId{1}, OrderSide::kBuy, Price{10},
                                Quantity{1}, TimeInForce::kGoodTillCancel));
  OrderBook ask_book;
  ASSERT_TRUE(ask_book.AddLimit(UserId{1}, OrderSide::kSell, Price{10},
                                Quantity{1}, TimeInForce::kGoodTillCancel));
  EXPECT_NE(bid_book.ToHash(), ask_book.ToHash());
}

TEST(OrderBook, AllocationFailureRollsBackRestingInsertion) {
  struct FailingResource : std::pmr::memory_resource {
    size_t calls = 0;
    size_t fail_at = 0;
    void* do_allocate(size_t bytes, size_t alignment) override {
      if (++calls == fail_at) throw std::bad_alloc();
      return std::pmr::new_delete_resource()->allocate(bytes, alignment);
    }
    void do_deallocate(void* p, size_t bytes, size_t alignment) override {
      std::pmr::new_delete_resource()->deallocate(p, bytes, alignment);
    }
    bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
      return this == &other;
    }
  };
  struct DefaultResourceGuard {
    std::pmr::memory_resource* previous;
    explicit DefaultResourceGuard(std::pmr::memory_resource* resource)
        : previous(std::pmr::set_default_resource(resource)) {}
    ~DefaultResourceGuard() { std::pmr::set_default_resource(previous); }
  };
  for (size_t fail_at = 1; fail_at <= 8; ++fail_at) {
    FailingResource resource;
    resource.fail_at = fail_at;
    DefaultResourceGuard guard(&resource);
    OrderBook book;
    std::vector<OrderId> ids;
    bool failed = false;
    for (unsigned i = 0; i < 2048 && !failed; ++i) {
      const auto hash = book.ToHash();
      const auto bid = book.BestBid();
      try {
        auto result = book.AddLimit(UserId{i}, OrderSide::kBuy,
                                    Price{i % 2 ? 10 + i / 2 : 10}, Quantity{1},
                                    TimeInForce::kGoodTillCancel);
        ASSERT_TRUE(result);
        ids.push_back(result->order_id);
      } catch (const std::bad_alloc&) {
        failed = true;
        EXPECT_EQ(book.ToHash(), hash);
        EXPECT_EQ(book.BestBid(), bid);
      }
    }
    ASSERT_TRUE(failed);
    for (OrderId id : ids) EXPECT_TRUE(book.Cancel(id));
    EXPECT_FALSE(book.BestBid());
    EXPECT_FALSE(book.BestAsk());
    auto retried = book.AddLimit(UserId{1}, OrderSide::kBuy, Price{1}, Quantity{1},
                                 TimeInForce::kGoodTillCancel);
    ASSERT_TRUE(retried);
    EXPECT_TRUE(book.Cancel(retried->order_id));
  }
}

TEST(OrderNodePool, AlignsRecyclesAndReleasesNodes) {
  struct TrackingResource : std::pmr::memory_resource {
    size_t live_bytes = 0;
    size_t allocations = 0;
    void* do_allocate(size_t bytes, size_t alignment) override {
      void* p = std::pmr::new_delete_resource()->allocate(bytes, alignment);
      live_bytes += bytes;
      ++allocations;
      return p;
    }
    void do_deallocate(void* p, size_t bytes, size_t alignment) override {
      live_bytes -= bytes;
      std::pmr::new_delete_resource()->deallocate(p, bytes, alignment);
    }
    bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
      return this == &other;
    }
  } upstream;
  {
    OrderNodePool pool(&upstream), other(&upstream);
    EXPECT_TRUE(pool.is_equal(pool));
    EXPECT_FALSE(pool.is_equal(other));
    for (size_t bytes : {0u, 1u, 8u, 16u, 17u, 32u, 48u, 64u, 127u, 128u, 129u, 256u}) {
      for (size_t alignment : {1u, 2u, 4u, 8u, 16u, 32u, 64u}) {
        std::vector<void*> blocks;
        for (unsigned i = 0; i < 130; ++i) {
          void* p = pool.allocate(bytes, alignment);
          EXPECT_EQ(reinterpret_cast<uintptr_t>(p) % alignment, 0u);
          if ((bytes == 32 || bytes == 64) && alignment <= alignof(void*)) {
            EXPECT_EQ(reinterpret_cast<uintptr_t>(p) % bytes, 0u);
          }
          std::memset(p, 0xa5, bytes);
          blocks.push_back(p);
        }
        for (void* p : blocks) pool.deallocate(p, bytes, alignment);
      }
    }
    std::vector<void*> blocks;
    auto cycle = [&] {
      blocks.clear();
      for (unsigned i = 0; i < 1000; ++i) blocks.push_back(pool.allocate(32, 8));
      for (void* p : blocks) pool.deallocate(p, 32, 8);
    };
    cycle();
    const size_t allocations = upstream.allocations;
    cycle();
    EXPECT_EQ(upstream.allocations, allocations);
    EXPECT_GT(upstream.live_bytes, 0u);
  }
  EXPECT_EQ(upstream.live_bytes, 0u);
}
}  // namespace order_book_v1
