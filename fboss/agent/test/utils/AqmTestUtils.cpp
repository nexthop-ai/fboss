/*
 *  Copyright (c) 2004-present, Facebook, Inc.
 *  All rights reserved.
 *
 *  This source code is licensed under the BSD-style license found in the
 *  LICENSE file in the root directory of this source tree. An additional grant
 *  of patent rights can be found in the PATENTS file in the same directory.
 *
 */

#include "fboss/agent/test/utils/AqmTestUtils.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <thread>

#include <gtest/gtest.h>

#include "fboss/agent/FbossError.h"
#include "fboss/agent/gen-cpp2/switch_config_types.h"
#include "fboss/agent/hw/gen-cpp2/hardware_stats_constants.h"
#include "fboss/agent/hw/switch_asics/HwAsic.h"
#include "fboss/agent/if/gen-cpp2/AgentHwTestCtrl.h"
#include "fboss/agent/if/gen-cpp2/AgentHwTestCtrlAsyncClient.h"
#include "fboss/agent/test/TestEnsembleIf.h"
#include "fboss/agent/test/utils/PortTestUtils.h"
#include "fboss/agent/types.h"
#include "fboss/lib/CommonUtils.h"

namespace {
static constexpr auto kJerichoWordSize{16};
static constexpr auto kJerichoEcnThresholdIncrements{1024};
} // namespace

namespace facebook::fboss::utility {

int applyYubaFloatingPointRounding(int threshold) {
  uint64_t val = static_cast<uint64_t>(threshold);
  constexpr int mantissaLength = 5;
  constexpr int maxMantissa = 0b11111;
  constexpr int maxExponent = 0b1111;
  constexpr int u64BitLength = 64;

  // Edge Case
  if (val == 0) {
    return 0;
  }

  // length of a uint64_t - MSB of the value gives
  // the number of bits to represent the value.
  int bitLength = u64BitLength - __builtin_clzll(val);

  // Number of bits preceding the 5 most significant bits
  int exponent = std::max(bitLength - mantissaLength, 0);
  int mantissa = val >> exponent;

  // Check upper limit for exponent.
  if (exponent > maxExponent) {
    mantissa = maxMantissa;
    exponent = maxExponent;
  }

  // Threshold is a rounded value based on 9-bit representation.
  // Setting the lower bits to 1 will round up to max representable
  // value for the given 9-bits.
  int lower_bits = (1 << exponent) - 1;

  // Add one more buffer, since q_size must be pass threshold to mark/drop
  return ((mantissa << exponent) | lower_bits) + 1;
}

int getRoundedBufferThreshold(
    const HwAsic* asic,
    int expectedThreshold,
    bool roundUp) {
  int threshold{};
  if (cfg::AsicType::ASIC_TYPE_EBRO == asic->getAsicType()) {
    /*
     * Ebro splits queue buffers into 16 blocks, watermarks and
     * ECN/WRED thresholds can only be reported / configured in
     * the order of these block thresholds as captured below.
     * Ebro (GB) is also brought up with the min-guarantee buffer profile,
     * for which the SDK programs a different CGM quantization table. Mirrors
     * lsai_wred_manager_gb_min_guarantee::m_voq_sms_thresh, defined in
     * sai/src/cgm/wred/sai_wred_manager_gb_min.h.
     *
     * Doc: https://fburl.com/nil3f15m
     */
    const std::vector<int> kEbroQuantizedThresholds{
        (50 * 384),
        (96 * 384),
        (192 * 384),
        (512 * 384),
        (1 * 1024 * 384),
        (2730 * 384),
        (6 * 1024 * 384),
        (7 * 1024 * 384),
        (8 * 1024 * 384),
        (9 * 1024 * 384),
        (10 * 1024 * 384),
        (12 * 1024 * 384),
        (14 * 1024 * 384),
        (15 * 1024 * 384),
        (16000 * 384)};
    auto it = std::lower_bound(
        kEbroQuantizedThresholds.begin(),
        kEbroQuantizedThresholds.end(),
        expectedThreshold);

    if (roundUp) {
      if (it == kEbroQuantizedThresholds.end()) {
        FbossError("Invalid threshold for ASIC, ", expectedThreshold);
      } else {
        threshold = *it;
      }
    } else {
      if (it != kEbroQuantizedThresholds.end() && *it == expectedThreshold) {
        threshold = *it;
      } else if (it != kEbroQuantizedThresholds.begin()) {
        threshold = *(std::prev(it));
      } else {
        FbossError("Invalid threshold for ASIC, ", expectedThreshold);
      }
    }
  } else if (
      asic->getAsicType() == cfg::AsicType::ASIC_TYPE_YUBA ||
      asic->getAsicType() == cfg::AsicType::ASIC_TYPE_G202X) {
    threshold = (applyYubaFloatingPointRounding(expectedThreshold) /
                 asic->getPacketBufferUnitSize()) *
        asic->getPacketBufferUnitSize();
  } else if (asic->getAsicType() == cfg::AsicType::ASIC_TYPE_JERICHO2) {
    // Jericho2 ECN thresholds are in multiples of 1K
    threshold = kJerichoEcnThresholdIncrements *
        ceil(static_cast<double>(expectedThreshold) /
             kJerichoEcnThresholdIncrements);
  } else {
    // Thresholds are applied in multiples of unit buffer size
    auto bufferUnitSize = asic->getPacketBufferUnitSize();
    /*
     * Round up:
     * For expected threshold of 300B with round up, we need 2 cells worth
     * bytes in case of TH3, to get the same, we do 300 / CELLSIZE to find
     * the number of CELLs needed to accommodate this size, which comes out
     * to be 1.18 (rounded up to 2) and then multiply it by CELLSIZE
     * to get the number of bytes for 2 cells, which will be 508B.
     *
     * Round down:
     * For expected threshold of 600B with round down, we need 2 cell worth
     * bytes in case of TH3 (no use case), to get the same, we do
     * 600 / CELLSIZE to find the number of CELLs needed to accommodate this
     * size, which comes out to be 2.36 (integer round down to 2) and then
     * multiply it by CELLSIZE to get the number of bytes for 2 cells, which
     * will be 508B.
     */
    threshold = roundUp ? bufferUnitSize *
            ceil(static_cast<double>(expectedThreshold) / bufferUnitSize)
                        : bufferUnitSize *
            floor(static_cast<double>(expectedThreshold) / bufferUnitSize);
  }

  return threshold;
}

size_t getEffectiveBytesPerPacket(const HwAsic* asic, int pktSizeBytes) {
  auto bufferDescriptorBytes = asic->getPacketBufferDescriptorSize();

  size_t effectiveBytesPerPkt;
  if (asic->getAsicType() == cfg::AsicType::ASIC_TYPE_JERICHO2) {
    // For Jericho2, the buffer unit size does not matter, each packet has
    // the overhead added to it and rounded to the next multiple of word size.
    effectiveBytesPerPkt = kJerichoWordSize *
        ((pktSizeBytes + bufferDescriptorBytes + kJerichoWordSize - 1) /
         kJerichoWordSize);
  } else {
    auto packetBufferUnitBytes = asic->getPacketBufferUnitSize();
    assert(packetBufferUnitBytes);
    effectiveBytesPerPkt = packetBufferUnitBytes *
        ((pktSizeBytes + bufferDescriptorBytes + packetBufferUnitBytes - 1) /
         packetBufferUnitBytes);
  }
  return effectiveBytesPerPkt;
}

double getAlphaFromScalingFactor(
    const HwAsic* asic,
    cfg::MMUScalingFactor scalingFactor) {
  int powof = asic->getBufferDynThreshFromScalingFactor(scalingFactor);
  return pow(2, powof);
}

uint32_t getQueueLimitBytes(
    const HwAsic* asic,
    std::shared_ptr<apache::thrift::Client<utility::AgentHwTestCtrl>> client,
    std::optional<cfg::MMUScalingFactor> queueScalingFactor) {
  uint32_t queueLimitBytes{0};
  if (queueScalingFactor.has_value()) {
    // Dynamic queue limit for this platform!
    double alpha = getAlphaFromScalingFactor(asic, queueScalingFactor.value());
    uint32_t sharedPoolLimitBytes{0};
    if (asic->isSupported(
            HwAsic::Feature::EGRESS_POOL_AVAILABLE_SIZE_ATTRIBUTE_SUPPORTED)) {
      sharedPoolLimitBytes = client->sync_getEgressSharedPoolLimitBytes();
    } else {
      sharedPoolLimitBytes = asic->getMMUSizeBytes();
    }
    queueLimitBytes =
        static_cast<uint32_t>(sharedPoolLimitBytes * alpha / (1 + alpha));
  } else {
    queueLimitBytes = asic->getStaticQueueLimitBytes();
  }
  return queueLimitBytes;
}

HwPortStats sendPacketsWithQueueBuildup(
    std::function<void(PortID port, int numPacketsToSend)> sendPktsFn,
    TestEnsembleIf* ensemble,
    PortID port,
    int numPackets,
    std::optional<int> queueId,
    std::optional<int> aqmThresholdPackets) {
  auto getPortOutPackets = [&](const HwPortStats& stats) -> int64_t {
    return *stats.outUnicastPkts_() + *stats.outMulticastPkts_() +
        *stats.outBroadcastPkts_();
  };
  // Packets that are no longer in the queue being built up.
  auto getDrainedPackets = [&](const HwPortStats& stats) -> int64_t {
    if (!queueId.has_value()) {
      return getPortOutPackets(stats);
    }
    const auto& queueOut = *stats.queueOutPackets_();
    auto it = queueOut.find(*queueId);
    return it == queueOut.end() ? 0 : it->second;
  };
  // TODO(T222156403): Move getLatestPortStats retry logic from AgentHwTest to
  // AgentEnsemble. This retry logic won't be needed once the same logic is
  // moved.
  auto getLatestPortStats = [&](PortID port) -> HwPortStats {
    // Stats collection from SwSwitch is async, wait for stats
    // being available before returning here.
    HwPortStats portStats;
    checkWithRetry(
        [&]() {
          portStats = ensemble->getLatestPortStats(port);
          // Check collect timestamp is valid
          return *portStats.timestamp_() !=
              hardware_stats_constants::STAT_UNINITIALIZED();
        },
        120,
        std::chrono::milliseconds(1000),
        " fetch port stats");
    return portStats;
  };
  // Stats timestamps are in seconds. A sample is only trusted if it was
  // collected in a later second than the last send.
  auto nowSeconds = []() -> int64_t {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
  };
  const HwPortStats statsAtStart = getLatestPortStats(port);
  HwPortStats prevStats = statsAtStart;
  // Disable TX to allow queue to build up
  utility::setCreditWatchdogAndPortTx(ensemble, port, false);
  // Prefill in batches. Though TX is disabled, some packets leave the queue
  // before dequeuing stops; how many depends on the ASIC.
  int batchSize = numPackets / 2;
  if (aqmThresholdPackets.has_value()) {
    batchSize = std::min(batchSize, *aqmThresholdPackets);
  }
  sendPktsFn(port, batchSize);
  int totalPacketsSent = batchSize;
  int64_t lastSendSeconds = nowSeconds();

  int64_t netOutPackets{0};
  int64_t newOutPackets{0};
  int64_t newPortOutPackets{0};
  bool freshStats{false};
  const int kNumRetries{30};
  // Without a leak, the loop waits this many retries before moving on.
  const int kZeroLeakRetries{10};
  const int kMaxRetries =
      kNumRetries * facebook::fboss::withRetriesMultiplier();
  int retries{0};
  WITH_RETRIES_N_TIMED(kNumRetries, std::chrono::milliseconds(1000), {
    retries++;
    const HwPortStats newStats = getLatestPortStats(port);
    // Stats are a cached snapshot; only a newer one shows whether the
    // counters have stopped moving.
    freshStats = *newStats.timestamp_() > lastSendSeconds &&
        *newStats.timestamp_() > *prevStats.timestamp_();
    netOutPackets =
        getDrainedPackets(newStats) - getDrainedPackets(statsAtStart);
    newOutPackets = getDrainedPackets(newStats) - getDrainedPackets(prevStats);
    newPortOutPackets =
        getPortOutPackets(newStats) - getPortOutPackets(prevStats);
    prevStats = newStats;
    if (freshStats && netOutPackets == totalPacketsSent) {
      // Everything sent so far has left the queue: dequeuing has not stopped
      // yet. A new batch only goes out once the queue is empty, so the queue
      // never holds more than one batch. Batches no larger than the AQM
      // threshold keep it below the threshold, so no batch packet is marked
      // or dropped, and the packets still held when dequeuing stops sit at
      // the front of the queue where the test expects unmarked packets.
      if (retries < kMaxRetries) {
        sendPktsFn(port, batchSize);
        totalPacketsSent += batchSize;
        lastSendSeconds = nowSeconds();
        freshStats = false;
      } else {
        XLOG(ERR) << "Queue " << (queueId.has_value() ? *queueId : -1)
                  << " on port " << port << " never held packets: all "
                  << totalPacketsSent
                  << " sent left it with TX disabled. Dequeuing did not stop.";
      }
    }
<<<<<<< HEAD
    // Wait for the port to start sending out packets for any leaks from
    // residual credits. Tomahawk3 does not always have residual credits so
    // allow the test to continue after all the retries are exhausted.
    EXPECT_EVENTUALLY_TRUE(netOutPackets > 0 || retries == kNumRetries);
    // Check if the number of packets sent out of the switch is less than the
    // number of packets that were sent to it to verify that the queue is built.
=======
    EXPECT_EVENTUALLY_TRUE(freshStats);
    // Wait for any packets that leave the queue before dequeuing stops.
    // Tomahawk3 does not always leak any, so allow the test to continue after
    // all the retries are exhausted.
    EXPECT_EVENTUALLY_TRUE(
        netOutPackets > 0 ||
        retries >= kZeroLeakRetries * facebook::fboss::withRetriesMultiplier());
    // Some packets are still in the queue, so it has built up.
>>>>>>> ffae523664 (NO-NOS: Fix ECN threshold tests on TH6 by filling to the AQM threshold before the burst (#3489))
    EXPECT_EVENTUALLY_LT(netOutPackets, totalPacketsSent);
    // Dequeuing and port TX have both stopped.
    EXPECT_EVENTUALLY_EQ(newOutPackets, 0);
    EXPECT_EVENTUALLY_EQ(newPortOutPackets, 0);
  });
  const HwPortStats kStatsWithTxDisabled = prevStats;

  XLOG(DBG3) << "Packets that left the queue with TX disabled: "
             << netOutPackets << " of " << totalPacketsSent << " sent";
  // Packets that left the queue do not contribute to the build up. Send
  // enough again so that numPackets are in the queue.
  int queuedPackets = totalPacketsSent - netOutPackets;
  if (aqmThresholdPackets.has_value() && queuedPackets < *aqmThresholdPackets &&
      *aqmThresholdPackets < numPackets) {
    // AQM decides at enqueue, against an average queue size that is
    // refreshed periodically. In one burst across the threshold, every packet
    // sees the pre-burst average and few or none are marked. Fill to the
    // threshold, let the average catch up, then send the rest.
    sendPktsFn(port, *aqmThresholdPackets - queuedPackets);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    queuedPackets = *aqmThresholdPackets;
  }
  if (queuedPackets < numPackets) {
    sendPktsFn(port, numPackets - queuedPackets);
  }

  // Enable TX to send traffic out
  utility::setCreditWatchdogAndPortTx(ensemble, port, true);

  // Return the stats at the point when port stopped actual TX!
  return kStatsWithTxDisabled;
}

}; // namespace facebook::fboss::utility
