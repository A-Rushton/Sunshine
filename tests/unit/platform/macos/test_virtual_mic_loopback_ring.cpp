/**
 * @file tests/unit/platform/macos/test_virtual_mic_loopback_ring.cpp
 * @brief Tests for the sample-time-indexed loopback ring used by the virtual microphone plugin.
 */
#ifdef __APPLE__
  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <array>
  #include <atomic>
  #include <chrono>
  #include <cstdint>
  #include <memory>
  #include <thread>

  // local includes
  #include <src/platform/macos/virtual_mic_driver/loopback_ring.h>

namespace {
  constexpr std::uint32_t kBlock = 512;

  using block_t = std::array<float, kBlock>;

  // Encodes a sample time as a non-zero value that a float represents exactly, so silence is distinguishable.
  float marker(std::uint64_t sample_time) {
    return static_cast<float>(sample_time % (1U << 23) + 1);
  }

  block_t marked_block(std::uint64_t sample_time) {
    block_t block {};
    for (std::uint32_t i = 0; i < kBlock; ++i) {
      block[i] = marker(sample_time + i);
    }
    return block;
  }

  bool is_silent(const block_t &block) {
    for (const float sample : block) {
      if (sample != 0.0f) {
        return false;
      }
    }
    return true;
  }

  class VmicLoopbackRing: public testing::Test {
  protected:
    void SetUp() override {
      ring = std::make_unique<vmic_ring>();
      vmic_ring_init(ring.get());
    }

    block_t read(std::uint64_t sample_time) {
      block_t block {};
      block.fill(-1.0f);
      vmic_ring_read(ring.get(), block.data(), kBlock, sample_time);
      return block;
    }

    void write(std::uint64_t sample_time) {
      const block_t block = marked_block(sample_time);
      vmic_ring_write(ring.get(), block.data(), kBlock, sample_time);
    }

    std::unique_ptr<vmic_ring> ring;
  };
}  // namespace

TEST_F(VmicLoopbackRing, ReadOfUnwrittenTimeIsSilence) {
  EXPECT_TRUE(is_silent(read(0)));
}

TEST_F(VmicLoopbackRing, WriteThenReadAtSameTimelineReturnsSamples) {
  write(1000);
  EXPECT_EQ(read(1000), marked_block(1000));
}

TEST_F(VmicLoopbackRing, StaleSamplesNeverReplayed) {
  write(0);
  EXPECT_TRUE(is_silent(read(VMIC_RING_CAPACITY_FRAMES + kBlock)));
  // The same slots one lap later hold samples written for a different time.
  EXPECT_TRUE(is_silent(read(VMIC_RING_CAPACITY_FRAMES)));
}

TEST_F(VmicLoopbackRing, ClearDropsPendingAudio) {
  write(0);
  vmic_ring_clear(ring.get());
  EXPECT_TRUE(is_silent(read(0)));
}

TEST_F(VmicLoopbackRing, WrapAroundPreservesOrder) {
  for (std::uint64_t block = 0; block < 10'000; ++block) {
    const std::uint64_t sample_time = block * kBlock;
    write(sample_time);
    ASSERT_EQ(read(sample_time), marked_block(sample_time)) << "block " << block;
  }
}

TEST_F(VmicLoopbackRing, PartiallyWrittenReadIsSilentOnlyWhereUnwritten) {
  write(kBlock);
  const block_t block = read(kBlock / 2);
  for (std::uint32_t i = 0; i < kBlock; ++i) {
    EXPECT_EQ(block[i], i < kBlock / 2 ? 0.0f : marker(kBlock / 2 + i)) << "frame " << i;
  }
}

// The mic and feed IO threads wake at the same period boundary N in either order. The mic reads input time
// N - kBlock delayed by the loopback offset, so it only ever reads frames the feed wrote in earlier cycles.
TEST_F(VmicLoopbackRing, ReadBeforeWriteWithinCycleIsContinuous) {
  const auto other_order = std::make_unique<vmic_ring>();
  vmic_ring_init(other_order.get());
  constexpr std::uint64_t kLag = kBlock + VMIC_LOOPBACK_OFFSET_FRAMES;
  for (std::uint64_t cycle = 0; cycle < 200; ++cycle) {
    const std::uint64_t now = cycle * kBlock;
    const block_t written = marked_block(now);
    if (now < kLag) {
      write(now);
      vmic_ring_write(other_order.get(), written.data(), kBlock, now);
      continue;
    }
    const std::uint64_t read_time = now - kLag;

    const block_t read_first = read(read_time);
    write(now);

    vmic_ring_write(other_order.get(), written.data(), kBlock, now);
    block_t write_first {};
    vmic_ring_read(other_order.get(), write_first.data(), kBlock, read_time);

    ASSERT_EQ(read_first, marked_block(read_time)) << "cycle " << cycle;
    ASSERT_EQ(write_first, read_first) << "cycle " << cycle;
  }
}

TEST_F(VmicLoopbackRing, SkippedReaderCycleKeepsDelayFixed) {
  for (std::uint64_t cycle = 0; cycle < 8; ++cycle) {
    write(cycle * kBlock);
  }
  EXPECT_EQ(read(2 * kBlock), marked_block(2 * kBlock));
  // The reader misses the cycle for 3 * kBlock; the next read is still located purely by sample time.
  EXPECT_EQ(read(4 * kBlock), marked_block(4 * kBlock));
  EXPECT_EQ(read(5 * kBlock), marked_block(5 * kBlock));
}

TEST_F(VmicLoopbackRing, SkippedWriterCycleIsSilenceNotReplay) {
  write(0);
  write(2 * kBlock);
  EXPECT_TRUE(is_silent(read(kBlock)));
  EXPECT_EQ(read(2 * kBlock), marked_block(2 * kBlock));
}

TEST_F(VmicLoopbackRing, ConcurrentProducerConsumer) {
  using clock = std::chrono::steady_clock;
  constexpr auto kPeriod = std::chrono::microseconds(1'000'000LL * kBlock / 48'000);
  constexpr auto kDuration = std::chrono::seconds(5);
  const auto start = clock::now();
  const std::int64_t cycles = kDuration / kPeriod;

  std::thread writer([&] {
    for (std::int64_t cycle = 0; cycle < cycles; ++cycle) {
      std::this_thread::sleep_until(start + cycle * kPeriod);
      write(cycle * kBlock);
    }
  });

  std::uint64_t torn = 0;
  std::uint64_t silent = 0;
  std::uint64_t checked = 0;
  constexpr std::int64_t kWarmupCycles = 4;
  for (std::int64_t cycle = kWarmupCycles; cycle < cycles; ++cycle) {
    std::this_thread::sleep_until(start + cycle * kPeriod);
    const std::uint64_t read_time = cycle * kBlock - kBlock - VMIC_LOOPBACK_OFFSET_FRAMES;
    block_t block {};
    vmic_ring_read(ring.get(), block.data(), kBlock, read_time);
    for (std::uint32_t i = 0; i < kBlock; ++i) {
      ++checked;
      if (block[i] == 0.0f) {
        ++silent;
      } else if (block[i] != marker(read_time + i)) {
        ++torn;
      }
    }
  }
  writer.join();

  EXPECT_EQ(torn, 0U);
  // Scheduling jitter on a loaded machine may occasionally starve the writer, but never routinely.
  EXPECT_LE(silent, checked / 100);
}
#endif
