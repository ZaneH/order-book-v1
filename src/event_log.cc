#include "../include/event_log.h"

#include <algorithm>
#include <locale>
#include <stdexcept>
#include <string_view>
#include <type_traits>

namespace order_book_v1 {
template <typename First, typename... Args>
std::ostream& WriteSpaceSep(std::ostream& os, const First& first,
                            const Args&... xs) {
  os << first;
  ((os << ' ' << xs), ...);
  return os;
}

std::ostream& operator<<(std::ostream& os, const AddLimitOrderEvent& event) {
  if (!event.price.has_value() || !event.tif.has_value())
    return os << "INVALID_LIMIT_ORDER";
  WriteSpaceSep(os, "ADDLIMIT", event.creator_id, event.side, event.qty,
                event.price.value(), event.tif.value());
  return os;
}

std::ostream& operator<<(std::ostream& os, const AddMarketOrderEvent& event) {
  WriteSpaceSep(os, "ADDMARKET", event.creator_id, event.side, event.qty);
  return os;
}

std::ostream& operator<<(std::ostream& os, const CancelOrderEvent& event) {
  WriteSpaceSep(os, "CANCEL", event.order_id);
  return os;
}

std::ostream& operator<<(std::ostream& os, const LoggedEvent& record) {
  os << record.event_seq << " ";
  std::visit([&os](auto&& args) { os << args; }, record.event);
  return os;
}

EventLog::EventLog(std::ostream* dst) : dst_(dst) {}

void EventLog::AppendEvent(const OrderBookEvent& event) {
  const uint32_t sequence = event_seq_++;
  if (dst_->flags() != (std::ios_base::skipws | std::ios_base::dec) ||
      !dst_->good() || dst_->width() != 0 || dst_->tie() != nullptr ||
      dst_->getloc() != std::locale::classic()) {
    *dst_ << LoggedEvent{.event_seq = sequence, .event = event} << "\n";
    return;
  }

  // At most five uint32 fields plus fixed tokens fit in 128 bytes.
  char buffer[128];
  char* out = buffer;
  auto text = [&](std::string_view value) {
    if (value.size() > static_cast<size_t>(buffer + sizeof(buffer) - out))
      throw std::length_error("Event log record exceeds buffer");
    out = std::copy(value.begin(), value.end(), out);
  };
  auto number = [&](uint32_t value) {
    static constexpr char pairs[] =
        "0001020304050607080910111213141516171819"
        "2021222324252627282930313233343536373839"
        "4041424344454647484950515253545556575859"
        "6061626364656667686970717273747576777879"
        "8081828384858687888990919293949596979899";
    char digits[10];  // Every uint32 fits; writing backward avoids a length pass.
    char* first = digits + sizeof(digits);
    while (value >= 100) {
      const auto pair = (value % 100) * 2;
      value /= 100;
      *--first = pairs[pair + 1];
      *--first = pairs[pair];
    }
    if (value >= 10) {
      *--first = pairs[value * 2 + 1];
      *--first = pairs[value * 2];
    } else {
      *--first = static_cast<char>('0' + value);
    }
    text(std::string_view{first, static_cast<size_t>(digits + sizeof(digits) - first)});
  };
  auto side = [&](OrderSide value) {
    if (value == OrderSide::kBuy) text("BUY");
    else if (value == OrderSide::kSell) text("SELL");
  };
  number(sequence);
  text(" ");
  std::visit([&](const auto& value) {
    using T = std::decay_t<decltype(value)>;
    if constexpr (std::is_same_v<T, AddLimitOrderEvent>) {
      if (!value.price || !value.tif) {
        text("INVALID_LIMIT_ORDER");
        return;
      }
      text("ADDLIMIT ");
      number(value.creator_id.v);
      text(" ");
      side(value.side);
      text(" ");
      number(value.qty.v);
      text(" ");
      number(value.price->v);
      text(" ");
      if (*value.tif == TimeInForce::kGoodTillCancel) text("GTC");
      else if (*value.tif == TimeInForce::kImmediateOrCancel) text("IOC");
    } else if constexpr (std::is_same_v<T, AddMarketOrderEvent>) {
      text("ADDMARKET ");
      number(value.creator_id.v);
      text(" ");
      side(value.side);
      text(" ");
      number(value.qty.v);
    } else {
      text("CANCEL ");
      number(value.order_id.v);
    }
  }, event);
  text("\n");
  dst_->write(buffer, out - buffer);
  if (!*dst_) *dst_ << "";  // Preserve failbit/exception behavior of chained insertions.
}

uint32_t EventLog::event_seq() { return event_seq_; }
std::ostream* EventLog::dst_stream() { return dst_; }
}  // namespace order_book_v1
