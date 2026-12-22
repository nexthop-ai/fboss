/*
 *  Copyright (c) 2004-present, Facebook, Inc.
 *  All rights reserved.
 *
 *  This source code is licensed under the BSD-style license found in the
 *  LICENSE file in the root directory of this source tree. An additional grant
 *  of patent rights can be found in the PATENTS file in the same directory.
 *
 */
#pragma once

#include <cstdint>
#include <memory>
#include <optional>

#include "fboss/agent/gen-cpp2/switch_config_types.h"
#include "fboss/agent/if/gen-cpp2/AgentHwTestCtrl.h"

namespace facebook::fboss {

class HwAsic;
class HwPortStats;
class TestEnsembleIf;
struct PortID;

namespace utility {
int getRoundedBufferThreshold(
    const HwAsic* asic,
    int threshold,
    bool roundUp = true);

/*
 * A packet being forwarded in HW will have a buffer descriptor associated
 * with it. Also, a single packet being forwarded in HW will be split into
 * multiple ASIC specific internal buffers/cells. The effective memory usage
 * of a single packet in the ASIC would be packet size + buffer descriptor
 * size and will be in multiples of internal buffers / cells.
 */
size_t getEffectiveBytesPerPacket(const HwAsic* asic, int packetSizeInBytes);

double getAlphaFromScalingFactor(
    const HwAsic* asic,
    cfg::MMUScalingFactor scalingFactor);

uint32_t getQueueLimitBytes(
    const HwAsic* asic,
    std::shared_ptr<apache::thrift::Client<utility::AgentHwTestCtrl>> client,
    std::optional<cfg::MMUScalingFactor> queueScalingFactor);

/*
 * Disables TX on the port and leaves numPackets sitting in the egress queue.
 *
 * Disabling TX does not stop dequeuing on every ASIC. Some send a few packets
 * before TX stops; on others (TH4 and later) TX disable only stalls the MAC,
 * and the MMU keeps dequeuing into the buffers between it and the MAC until
 * they fill, which takes hundreds of small packets. With queueId, packets
 * that left that queue are counted as gone and sent again, so the queue
 * really holds numPackets. Without it, only packets that left the port are
 * counted.
 *
 * With aqmThresholdPackets, the queue is filled to that many packets and
 * given time for the AQM average queue size to catch up before the rest are
 * sent, so every packet above the threshold sees it crossed.
 */
HwPortStats sendPacketsWithQueueBuildup(
    std::function<void(PortID port, int numPacketsToSend)> sendPktsFn,
    TestEnsembleIf* ensemble,
    PortID port,
    int numPackets,
    std::optional<int> queueId = std::nullopt,
    std::optional<int> aqmThresholdPackets = std::nullopt);

} // namespace utility

} // namespace facebook::fboss
