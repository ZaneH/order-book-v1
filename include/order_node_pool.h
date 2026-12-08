#ifndef INCLUDE_ORDER_NODE_POOL_H_
#define INCLUDE_ORDER_NODE_POOL_H_

#include <algorithm>
#include <array>
#include <cstddef>
#include <memory>
#include <memory_resource>
#include <type_traits>

namespace order_book_v1 {
// Recycle small nodes in O(1), without searching pool chunk address ranges.
class OrderNodePool final : public std::pmr::memory_resource {
 public:
  explicit OrderNodePool(
      std::pmr::memory_resource* upstream = std::pmr::get_default_resource())
      : upstream_(upstream) {}
  OrderNodePool(const OrderNodePool&) = delete;
  OrderNodePool& operator=(const OrderNodePool&) = delete;
  ~OrderNodePool() override {
    while (chunks_) {
      Chunk* chunk = chunks_;
      chunks_ = chunk->next;
      upstream_->deallocate(chunk, chunk->bytes, alignof(Chunk));
    }
  }

 private:
  struct FreeBlock { FreeBlock* next; };
  struct Chunk { Chunk* next; size_t bytes; };
  struct SizeClass {
    FreeBlock* free = nullptr;
    std::byte* next = nullptr;
    size_t remaining = 0;
  };
  static constexpr size_t kAlignment = alignof(FreeBlock);
  static constexpr size_t kClasses = 128 / kAlignment;
  static constexpr size_t kBatch = 64;
  static_assert(kAlignment >= sizeof(FreeBlock));
  std::pmr::memory_resource* upstream_;
  // Retain exact batch capacity, without geometric backing-arena tail waste.
  Chunk* chunks_ = nullptr;
  std::array<SizeClass, kClasses> classes_{};

  static bool Small(size_t bytes, size_t alignment) {
    return bytes <= kAlignment * kClasses && alignment <= kAlignment;
  }
  static size_t Index(size_t bytes) {
    return (std::max(bytes, sizeof(FreeBlock)) - 1) / kAlignment;
  }
  void* do_allocate(size_t bytes, size_t alignment) override {
    if (!Small(bytes, alignment)) return upstream_->allocate(bytes, alignment);
    const size_t index = Index(bytes);
    auto& pool = classes_[index];
    if (pool.free) {
      FreeBlock* result = pool.free;
      pool.free = result->next;
      std::destroy_at(result);
      return result;
    }
    const size_t stride = (index + 1) * kAlignment;
    if (!pool.remaining) {
      const size_t payload = stride * kBatch;
      const size_t bytes = sizeof(Chunk) + 63 + payload;
      auto* chunk = std::construct_at(
          static_cast<Chunk*>(upstream_->allocate(bytes, alignof(Chunk))),
          Chunk{chunks_, bytes});
      chunks_ = chunk;
      // Align slots within ordinary backing, avoiding over-aligned heap calls.
      void* start = chunk + 1;
      size_t space = bytes - sizeof(Chunk);
      pool.next = static_cast<std::byte*>(std::align(64, payload, start, space));
      pool.remaining = kBatch;
    }
    void* result = pool.next;
    pool.next += stride;
    --pool.remaining;
    return result;
  }
  void do_deallocate(void* p, size_t bytes, size_t alignment) override {
    if (!Small(bytes, alignment)) {
      upstream_->deallocate(p, bytes, alignment);
      return;
    }
    const size_t index = Index(bytes);
    auto& pool = classes_[index];
    pool.free = std::construct_at(static_cast<FreeBlock*>(p), FreeBlock{pool.free});
  }
  bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
    return this == &other;
  }
};
// Move/swap the allocator with its tree nodes when a book changes owners.
template <class T>
struct NodeAllocator {
  using value_type = T;
  using propagate_on_container_move_assignment = std::true_type;
  using propagate_on_container_swap = std::true_type;

  std::pmr::memory_resource* resource;
  explicit NodeAllocator(
      std::pmr::memory_resource* r = std::pmr::get_default_resource()) noexcept
      : resource(r) {}
  template <class U>
  NodeAllocator(const NodeAllocator<U>& other) noexcept : resource(other.resource) {}

  T* allocate(size_t count) {
    return std::pmr::polymorphic_allocator<T>{resource}.allocate(count);
  }
  void deallocate(T* p, size_t count) {
    std::pmr::polymorphic_allocator<T>{resource}.deallocate(p, count);
  }
  template <class U>
  bool operator==(const NodeAllocator<U>& other) const noexcept {
    return resource == other.resource;
  }
};
}  // namespace order_book_v1

#endif
