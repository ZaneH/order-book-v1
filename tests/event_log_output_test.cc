#include <iomanip>
#include <limits>
#include <locale>
#include <optional>
#include <random>
#include <streambuf>

#include "event_log_test.h"

namespace order_book_v1 {
std::ostream& operator<<(std::ostream& os, const LoggedEvent& record);

TEST_F(EventLogTest, StringifyEvents) {
  // Arrange
  ArrangeEvents({AddLimitOrderEvent{
                     UserId{6},
                     OrderSide::kBuy,
                     Quantity{2},
                     Price{10},
                     TimeInForce::kGoodTillCancel,
                 },
                 CancelOrderEvent{
                     OrderId{0},
                 },
                 AddMarketOrderEvent{
                     UserId{7},
                     OrderSide::kBuy,
                     Quantity{5},
                 }});

  // Assert
  std::string expected{
      "0 ADDLIMIT 6 BUY 2 10 GTC\n"
      "1 CANCEL 0\n"
      "2 ADDMARKET 7 BUY 5\n"};
  AssertOutput(expected);
  AssertEventSeq(3);
}

TEST_F(EventLogTest, InvalidLimitOrderEvent) {
  // Arrange
  ArrangeEvents({AddLimitOrderEvent{
      UserId{0},
      OrderSide::kBuy,
      Quantity{2},
      std::nullopt,
      std::nullopt,
  }});

  // Assert
  std::string expected{"0 INVALID_LIMIT_ORDER\n"};
  AssertOutput(expected);
  AssertEventSeq(1);
}
TEST_F(EventLogTest, CanonicalFormattingHandlesMaximumFieldsAndBothSides) {
  constexpr auto max = std::numeric_limits<uint32_t>::max();
  ArrangeEvents({AddLimitOrderEvent{UserId{max}, OrderSide::kSell, Quantity{max},
                                    Price{max}, TimeInForce::kImmediateOrCancel},
                 AddMarketOrderEvent{UserId{max}, OrderSide::kSell, Quantity{max}},
                 CancelOrderEvent{OrderId{max}}});
  AssertOutput("0 ADDLIMIT 4294967295 SELL 4294967295 4294967295 IOC\n"
               "1 ADDMARKET 4294967295 SELL 4294967295\n"
               "2 CANCEL 4294967295\n");
  AssertEventSeq(3);
}

TEST_F(EventLogTest, CustomNumericFormattingIsPreserved) {
  buf_ << std::hex << std::showbase;
  ArrangeEvents({CancelOrderEvent{OrderId{16}},
                 AddLimitOrderEvent{UserId{10}, OrderSide::kSell, Quantity{255},
                                    Price{4096}, TimeInForce::kImmediateOrCancel}});
  AssertOutput("0 CANCEL 0x10\n0x1 ADDLIMIT 0xa SELL 0xff 0x1000 IOC\n");
}

TEST_F(EventLogTest, FieldWidthIsPreserved) {
  buf_ << std::setw(8);
  ArrangeEvents({CancelOrderEvent{OrderId{1}}});
  AssertOutput("       0 CANCEL 1\n");
}

TEST_F(EventLogTest, CustomLocaleIsPreserved) {
  struct GroupedNumbers : std::numpunct<char> {
    char do_thousands_sep() const override { return '_'; }
    std::string do_grouping() const override { return "\3"; }
  };
  buf_.imbue(std::locale(std::locale::classic(), new GroupedNumbers));
  ArrangeEvents({CancelOrderEvent{OrderId{1000}}});
  AssertOutput("0 CANCEL 1_000\n");
}

TEST(EventLog, DecimalFormattingMatchesLegacyAtDigitBoundaries) {
  std::ostringstream actual, expected;
  EventLog log(&actual);
  uint32_t sequence = 0;
  for (uint32_t value : {0u, 1u, 9u, 10u, 99u, 100u, 999u, 1000u,
                         9999u, 10000u, 99999u, 100000u, 999999u, 1000000u,
                         9999999u, 10000000u, 99999999u, 100000000u,
                         999999999u, 1000000000u, UINT32_MAX}) {
    OrderBookEvent event = AddLimitOrderEvent{UserId{value}, OrderSide::kSell,
        Quantity{value}, Price{value}, TimeInForce::kImmediateOrCancel};
    log.AppendEvent(event);
    expected << LoggedEvent{.event_seq = sequence++, .event = event} << '\n';
  }
  EXPECT_EQ(actual.str(), expected.str());
}

TEST(EventLog, RandomRecordsMatchLegacyFormatting) {
  for (bool hexadecimal : {false, true}) {
    std::ostringstream actual, legacy;
    if (hexadecimal) {
      actual << std::hex << std::showbase;
      legacy << std::hex << std::showbase;
    }
    EventLog log(&actual);
    std::mt19937 random(7182);
    for (uint32_t i = 0; i < 1000; ++i) {
      auto next = [&] { return static_cast<uint32_t>(random()); };
      const auto side = static_cast<OrderSide>(next() % 4);
      OrderBookEvent event;
      switch (next() % 3) {
        case 0:
          event = AddLimitOrderEvent{UserId{next()}, side, Quantity{next()},
                                    i % 7 ? std::optional{Price{next()}} : std::nullopt,
                                    i % 11 ? std::optional{TimeInForce::kGoodTillCancel}
                                           : std::nullopt};
          break;
        case 1:
          event = AddMarketOrderEvent{UserId{next()}, side, Quantity{next()}};
          break;
        default:
          event = CancelOrderEvent{OrderId{next()}};
      }
      log.AppendEvent(event);
      legacy << LoggedEvent{.event_seq = i, .event = event} << '\n';
    }
    EXPECT_EQ(actual.str(), legacy.str());
    EXPECT_EQ(log.event_seq(), 1000u);
  }
}

TEST(EventLog, ShortWriteSetsErrorAndAdvancesSequence) {
  struct FailingBuffer : std::streambuf {
    std::streamsize xsputn(const char*, std::streamsize) override { return 0; }
  } buffer;
  std::ostream stream(&buffer);
  EventLog log(&stream);
  log.AppendEvent(CancelOrderEvent{OrderId{1}});
  EXPECT_TRUE(stream.bad());
  EXPECT_EQ(stream.rdstate(), std::ios_base::badbit | std::ios_base::failbit);
  EXPECT_EQ(log.event_seq(), 1u);
  stream.clear();
  stream.exceptions(std::ios_base::badbit);
  EXPECT_THROW(log.AppendEvent(CancelOrderEvent{OrderId{2}}), std::ios_base::failure);
  EXPECT_EQ(log.event_seq(), 2u);
  stream.clear();
  stream.exceptions(std::ios_base::failbit);
  EXPECT_THROW(log.AppendEvent(CancelOrderEvent{OrderId{3}}), std::ios_base::failure);
  EXPECT_EQ(log.event_seq(), 3u);
}
}  // namespace order_book_v1
