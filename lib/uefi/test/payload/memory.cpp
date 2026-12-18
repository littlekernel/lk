// Copyright (c) 2026 Kelvin Zhang
// Use of this source code is governed by a MIT-style license in LICENSE.
#include "payload.h"

namespace {

// A byte that depends on where it is and on whose buffer it is in, so that
// two allocations sharing memory show.
uint8_t pattern(size_t seed, size_t index) {
  return static_cast<uint8_t>(seed * 131 + index * 7 + 1);
}

void fill(uint8_t *buffer, size_t size, size_t seed) {
  for (size_t i = 0; i < size; i++) {
    buffer[i] = pattern(seed, i);
  }
}

bool holds(const uint8_t *buffer, size_t size, size_t seed) {
  for (size_t i = 0; i < size; i++) {
    if (buffer[i] != pattern(seed, i)) {
      return false;
    }
  }
  return true;
}

uint64_t end_of(const EfiMemoryDescriptor &d) {
  return d.physical_start + d.number_of_pages * EFI_PAGE_SIZE;
}

// The memory map, in a pool buffer the caller frees. Reads it the way GBL
// does before ExitBootServices(): ask for the size, allow for the map growing
// by the buffer itself.
struct MemoryMap {
  uint8_t *buffer = nullptr;
  size_t size = 0;
  size_t descriptor_size = 0;

  size_t count() const { return size / descriptor_size; }
  const EfiMemoryDescriptor &operator[](size_t i) const {
    return *reinterpret_cast<const EfiMemoryDescriptor *>(
        buffer + i * descriptor_size);
  }
  // The descriptor that has all of [address, address + length).
  const EfiMemoryDescriptor *find(uint64_t address, uint64_t length) const {
    for (size_t i = 0; i < count(); i++) {
      const EfiMemoryDescriptor &d = (*this)[i];
      if (address >= d.physical_start && address <= end_of(d) &&
          length <= end_of(d) - address) {
        return &d;
      }
    }
    return nullptr;
  }
};

void read_memory_map(MemoryMap *map) {
  size_t key = 0;
  uint32_t version = 0;
  size_t size = 0;
  ASSERT_EQ(EFI_STATUS_BUFFER_TOO_SMALL,
            bs()->get_memory_map(&size, nullptr, &key, &map->descriptor_size,
                                 &version));
  ASSERT_TRUE(size > 0);
  ASSERT_TRUE(map->descriptor_size >= sizeof(EfiMemoryDescriptor));
  ASSERT_EQ(0, size % map->descriptor_size);
  ASSERT_EQ(1, version);

  size += 8 * map->descriptor_size;
  void *buffer = nullptr;
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            bs()->allocate_pool(EFI_MEMORY_TYPE_LOADER_DATA, size, &buffer));
  bool keep = false;
  DEFER {
    if (!keep) {
      bs()->free_pool(buffer);
    }
  };
  size_t out_size = size;
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            bs()->get_memory_map(&out_size,
                                 static_cast<EfiMemoryDescriptor *>(buffer),
                                 &key, &map->descriptor_size, &version));
  map->buffer = static_cast<uint8_t *>(buffer);
  map->size = out_size;
  keep = true;
}

// Whether CopyMem() of 48 bytes at offset 16 of a buffer to offset `to` of it
// leaves what it should.
bool copy_mem_is_right(size_t to) {
  constexpr size_t kFrom = 16;
  constexpr size_t kLength = 48;
  uint8_t buffer[128];
  uint8_t expected[128];
  fill(buffer, sizeof(buffer), 3);
  fill(expected, sizeof(expected), 3);
  for (size_t i = 0; i < kLength; i++) {
    expected[to + i] = pattern(3, kFrom + i);
  }
  bs()->copy_mem(buffer + to, buffer + kFrom, kLength);
  return memcmp(buffer, expected, sizeof(buffer)) == 0;
}

}  // namespace

void test_pool() {
  // GBL's GlobalAlloc uses AllocatePool(LOADER_DATA) for non-page-multiple
  // allocations and relies on UEFI's 8-byte alignment guarantee.
  constexpr size_t kSizes[] = {1, 7, 8, 24, 100, 4096, 65536, 1 << 20};
  constexpr size_t kCount = sizeof(kSizes) / sizeof(kSizes[0]);
  uint8_t *buffers[kCount] = {};
  DEFER {
    for (uint8_t *buf : buffers) {
      if (buf != nullptr) {
        ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->free_pool(buf));
      }
    }
  };
  for (size_t i = 0; i < kCount; i++) {
    void *buffer = nullptr;
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              bs()->allocate_pool(EFI_MEMORY_TYPE_LOADER_DATA, kSizes[i],
                                  &buffer));
    ASSERT_TRUE(buffer != nullptr);
    buffers[i] = static_cast<uint8_t *>(buffer);
    ASSERT_EQ(0, reinterpret_cast<uintptr_t>(buffer) % 8);
    fill(buffers[i], kSizes[i], i);
  }
  for (size_t i = 0; i < kCount; i++) {
    ASSERT_TRUE(holds(buffers[i], kSizes[i], i));
  }

  void *buffer = nullptr;
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            bs()->allocate_pool(EFI_MEMORY_TYPE_LOADER_DATA, 16, nullptr));
  ASSERT_EQ(EFI_STATUS_OUT_OF_RESOURCES,
            bs()->allocate_pool(EFI_MEMORY_TYPE_LOADER_DATA, SIZE_MAX / 2,
                                &buffer));
}

void test_pages() {
  // GBL's GlobalAlloc routes page-multiple allocations to
  // AllocatePages(AllocateAnyPages, LOADER_DATA).
  constexpr size_t kPages = 64;
  constexpr size_t kBytes = kPages * EFI_PAGE_SIZE;
  EfiPhysicalAddr first = 0;
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            bs()->allocate_pages(EFI_ALLOCATOR_TYPE_ALLOCATE_ANY_PAGES,
                                 EFI_MEMORY_TYPE_LOADER_DATA, kPages, &first));
  DEFER { ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->free_pages(first, kPages)); };
  ASSERT_TRUE(first != 0);
  ASSERT_EQ(0, first % EFI_PAGE_SIZE);

  EfiPhysicalAddr second = 0;
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            bs()->allocate_pages(EFI_ALLOCATOR_TYPE_ALLOCATE_ANY_PAGES,
                                 EFI_MEMORY_TYPE_LOADER_DATA, kPages, &second));
  DEFER { ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->free_pages(second, kPages)); };
  ASSERT_EQ(0, second % EFI_PAGE_SIZE);
  ASSERT_TRUE(second + kBytes <= first || first + kBytes <= second);
  fill(reinterpret_cast<uint8_t *>(first), kBytes, 1);
  fill(reinterpret_cast<uint8_t *>(second), kBytes, 2);
  ASSERT_TRUE(holds(reinterpret_cast<uint8_t *>(first), kBytes, 1));
  ASSERT_TRUE(holds(reinterpret_cast<uint8_t *>(second), kBytes, 2));

  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            bs()->allocate_pages(EFI_ALLOCATOR_TYPE_ALLOCATE_ANY_PAGES,
                                 EFI_MEMORY_TYPE_LOADER_DATA, kPages, nullptr));
}

void test_memory_map() {
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            bs()->get_memory_map(nullptr, nullptr, nullptr, nullptr, nullptr));

  EfiPhysicalAddr pages = 0;
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            bs()->allocate_pages(EFI_ALLOCATOR_TYPE_ALLOCATE_ANY_PAGES,
                                 EFI_MEMORY_TYPE_LOADER_DATA, 2, &pages));
  DEFER { ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->free_pages(pages, 2)); };

  MemoryMap map;
  read_memory_map(&map);
  if (map.buffer == nullptr) {
    return;
  }
  DEFER { ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->free_pool(map.buffer)); };

  for (size_t i = 0; i < map.count(); i++) {
    const EfiMemoryDescriptor &d = map[i];
    ASSERT_TRUE(d.memory_type < EFI_MEMORY_TYPE_MAX_MEMORY_TYPE);
    ASSERT_EQ(0, d.physical_start % EFI_PAGE_SIZE);
    ASSERT_TRUE(d.number_of_pages > 0);
    // No memory is described twice.
    for (size_t j = 0; j < i; j++) {
      ASSERT_TRUE(end_of(d) <= map[j].physical_start ||
                  end_of(map[j]) <= d.physical_start);
    }
  }
  // The map accounts for the memory this application is made of and for
  // what it allocated. A descriptor counts 4 KiB pages; lib/uefi counts the
  // kernel's, so that with larger ones a descriptor ends short of its
  // memory, and of whichever of these lies in the rest.
  KNOWN_GAP(map.find(reinterpret_cast<uintptr_t>(&__ImageBase), image_size()) !=
            nullptr);
  KNOWN_GAP(map.find(pages, 2 * EFI_PAGE_SIZE) != nullptr);
  KNOWN_GAP(map.find(reinterpret_cast<uintptr_t>(map.buffer), map.size) !=
            nullptr);
}

void test_memory_services() {
  // CopyMem() copies as if through a third buffer, whichever way the two
  // ranges overlap. lib/uefi copies forwards, which is wrong for a destination
  // that starts inside the source.
  ASSERT_TRUE(copy_mem_is_right(0));
  ASSERT_TRUE(copy_mem_is_right(8));
  ASSERT_TRUE(copy_mem_is_right(16));
  KNOWN_GAP(copy_mem_is_right(40));
  ASSERT_TRUE(copy_mem_is_right(72));

  uint8_t buffer[96];
  uint8_t expected[96];
  fill(buffer, sizeof(buffer), 4);
  bs()->set_mem(buffer + 8, 80, 0xa5);
  bs()->set_mem(buffer, 0, 0x5a);
  for (size_t i = 0; i < sizeof(buffer); i++) {
    expected[i] = i < 8 || i >= 88 ? pattern(4, i) : 0xa5;
  }
  ASSERT_EQ(0, memcmp(buffer, expected, sizeof(buffer)));

  // The check value every CRC-32 implementation is tested against.
  char digits[] = "123456789";
  uint32_t crc = 0;
  ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->calculate_crc32(digits, 9, &crc));
  ASSERT_EQ(0xcbf43926, crc);
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            bs()->calculate_crc32(nullptr, 9, &crc));
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            bs()->calculate_crc32(digits, 9, nullptr));
}
