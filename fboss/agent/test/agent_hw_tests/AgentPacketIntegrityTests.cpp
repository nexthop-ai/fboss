// Copyright (c) Meta Platforms, Inc. and affiliates.

#include "fboss/agent/AgentFeatures.h"
#include "fboss/agent/HwAsicTable.h"
#include "fboss/agent/HwSwitchThriftClientTable.h"
#include "fboss/agent/PacketObserver.h"
#include "fboss/agent/RxPacket.h"
#include "fboss/agent/TxPacket.h"
#include "fboss/agent/packet/EthHdr.h"
#include "fboss/agent/packet/Ethertype.h"
#include "fboss/agent/packet/IPv6Hdr.h"
#include "fboss/agent/packet/PktFactory.h"
#include "fboss/agent/packet/UDPHeader.h"
#include "fboss/agent/state/MacEntry.h"
#include "fboss/agent/state/SwitchState.h"
#include "fboss/agent/state/Vlan.h"
#include "fboss/agent/test/AgentHwTest.h"
#include "fboss/agent/test/EcmpSetupHelper.h"
#include "fboss/agent/test/TestUtils.h"
#include "fboss/agent/test/utils/AgentTestAddressConstants.h"
#include "fboss/agent/test/utils/ConfigUtils.h"
#include "fboss/agent/test/utils/CoppTestUtils.h"
#include "fboss/agent/test/utils/PacketTestUtils.h"
#include "fboss/agent/test/utils/PortStatsTestUtils.h"
#include "fboss/agent/test/utils/QosTestUtils.h"
#include "fboss/agent/test/utils/TrapPacketUtils.h"
#include "fboss/lib/config/agent/CoppConfigUtils.h"

#include <fmt/format.h>
#include <folly/IPAddressV6.h>
#include <folly/ScopeGuard.h>
#include <folly/String.h>
#include <folly/json/dynamic.h>
#include <folly/logging/xlog.h>
#include <gflags/gflags.h>
#include <re2/re2.h>
#include <thrift/lib/cpp2/folly_dynamic/folly_dynamic.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <ranges>
#include <set>
#include <sstream>
#include <string_view>
#include <thread>

DECLARE_bool(multi_switch);

DEFINE_int32(
    packet_integrity_num_ports,
    0,
    "Ports that each carry a routed loop; 0 loops every interface port, so "
    "the whole datapath is loaded at once");
DEFINE_int32(
    packet_integrity_pkts_per_port,
    16,
    "Packets first injected into each port's loop per data pattern; more "
    "are added until the loop reaches --packet_integrity_target_line_rate_pct");
DEFINE_int32(
    packet_integrity_max_pkts_per_port,
    1024,
    "Most packets a loop gets per port while it is filled to line rate");
DEFINE_int32(
    packet_integrity_target_line_rate_pct,
    95,
    "Share of line rate, counting preamble and inter-packet gap, each loop "
    "is filled to; a port below it during the soak is logged. 0 skips the "
    "filling");
DEFINE_int32(
    packet_integrity_trap_batch_bytes,
    2 * 1024 * 1024,
    "Most bytes of looped packets trapped to the CPU at once, so the CPU "
    "queue does not overflow when full loops are collected");
// The largest default payload, 8192 bytes, plus the 48 bytes of IPv6 and UDP
// header stays under the 9000-byte interface MTU of the test configs.
DEFINE_string(
    packet_integrity_payload_sizes,
    "8192,1400,256",
    "Comma-separated UDP payload sizes, rotated packet by packet so every "
    "loop carries a mix of jumbo and short frames");
DEFINE_int32(
    packet_integrity_soak_secs,
    30,
    "Seconds each data pattern circulates before the packets are checked");
DEFINE_string(
    packet_integrity_patterns,
    "",
    "Comma-separated data patterns to run (e.g. incrementing,fill-ff); "
    "empty runs them all");
DEFINE_int32(
    packet_integrity_l2_snake_ports,
    0,
    "Ports chained into the L2 snake ring; 0 uses every interface port");
DEFINE_string(
    packet_integrity_ser_inject_pts,
    "EGR_PORTm,L2_ENTRY_SINGLEm",
    "XGS memories for the SER positive control, in order; the first one the "
    "chip SER-protects is used (TH6 does not protect EGR_PORTm). Empty skips "
    "it");
DEFINE_bool(
    packet_integrity_check_ser_stats,
    true,
    "Compare the SDK SER_STATS table (ECC/parity events per block) before and "
    "after traffic through the diag shell");
DEFINE_bool(
    packet_integrity_check_xgs_health,
    true,
    "Run the SDK's post-traffic health check (dsh hchk) on XGS chips after "
    "each data pattern, once its packets are collected");
DEFINE_int64(
    packet_integrity_seed,
    0,
    "Seed for the random data pattern and frame lengths; 0 picks one, which "
    "is logged so a failing run can be repeated");
DEFINE_bool(
    packet_integrity_check_xgs_interrupts,
    true,
    "Read the SDK interrupt counters (dsh intr show) around each pattern on "
    "XGS chips and list the ones that fired at the end of the test");
DEFINE_int32(
    packet_integrity_diag_lock_wait_secs,
    90,
    "How long a diag command waits for the diag shell lock while another "
    "client (an interactive or streaming diag shell session) holds it");

namespace facebook::fboss {

namespace {

// A packet integrity snake in two forms. routedSnake loops packets on each
// port through the full L3 pipeline (TTL decrement disabled); l2Snake chains
// every port into a ring of VLANs bridged by static MAC entries. The loops
// only carry the packets through the chip's buffers and pipelines: the test
// checks that the bits come back unchanged, not that they were forwarded
// correctly. Packets are trapped to the CPU and compared byte for byte from
// the IPv6 header on, and the chip's ECC, parity and CRC error counters must
// stay clean.

enum class LoopMode { ROUTED, L2_SNAKE };

constexpr uint32_t kMagic = 0x50494e54; // "PINT"
constexpr uint8_t kHopLimit = 255;
constexpr size_t kIpv6HopLimitOffset = 7;
constexpr int kCollectIdleSecs = 5;
// Corrupted packets per pattern to log in full, sent next to received.
constexpr int kHexDumpPackets = 3;
constexpr int32_t kTrapQueueReservedBytes = 4 * 1024 * 1024;

constexpr size_t kL3WireOffset = EthHdr::UNTAGGED_PKT_SIZE;
// Offset of the magic word in the bytes compared, which start at the IPv6
// header.
const size_t kMagicL3Offset = IPv6Hdr::SIZE + UDPHeader::size();
// Frame offset of the first payload byte on the wire: untagged Ethernet,
// IPv6 and UDP headers. Byte positions below count from the frame start.
const size_t kPayloadWireOffset = kL3WireOffset + kMagicL3Offset;
// A packet buffer stores a frame in fixed-size rows, so a stuck or weak bit
// in one row column flips the same offset modulo the row size in every frame
// that crosses it. DNX packet SRAM rows are 256 bytes; other chips use their
// packet buffer cell size (254 bytes on Tomahawk 5).
constexpr size_t kDnxSramRowBytes = 256;
// A column sweep packet sets every kSweepStride-th column, so the
// kSweepStride packets a port sends in a row cover every column between them.
constexpr size_t kSweepStride = 16;
// Preamble, start delimiter and minimum inter-packet gap: wire bytes a port
// sends per frame that its byte counters leave out.
constexpr uint64_t kWireOverheadBytes = 20;
constexpr int kRateWindowSecs = 5;
// Smallest random payload: just the magic and sequence words.
constexpr size_t kMinRandomPayload = 8;

// How each 32-bit payload word follows the previous one.
enum class WordStep { ADD, COMPLEMENT, ROTATE_LEFT };

struct DataPattern {
  std::string name;
  uint32_t start;
  WordStep step;
  uint32_t increment{0};
  // A port's packet n also sets every byte in the buffer row columns
  // n % kSweepStride, + kSweepStride, + 2 * kSweepStride, ... to the
  // complement of the fill: lone differing bytes that the port's packets
  // move across every column of a row.
  bool columnSweep{false};
  // If set, the payload is this bit string repeated, most significant bit
  // first, in place of the 32-bit words.
  std::string bitRepeat{};
  // Random bytes and a random payload length per packet, from the seed.
  bool random{false};
};

// An incrementing pattern, a checkerboard, walking ones and zeros, fills
// that drive every bit to both values and set neighbouring bits apart, 3-bit
// repeats that cross byte and word boundaries, random data and lengths, and
// column sweeps that target flips confined to one buffer row column.
const std::vector<DataPattern>& allDataPatterns() {
  static const std::vector<DataPattern> kPatterns = [] {
    std::vector<DataPattern> patterns = {
        // a5c3a5c3 a6c3b5c4 a7c3c5c5 ...
        {"incrementing", 0xa5c3a5c3, WordStep::ADD, 0x01001001},
        // 55555555 aaaaaaaa 55555555 ...
        {"checkerboard", 0x55555555, WordStep::COMPLEMENT},
        // 00000001 00000002 00000004 ... 80000000 00000001 ...
        {"walking-ones", 0x00000001, WordStep::ROTATE_LEFT},
        // fffffffe fffffffd fffffffb ... 7fffffff fffffffe ...
        {"walking-zeros", 0xfffffffe, WordStep::ROTATE_LEFT},
    };
    // fill-00: 00000000 00000000 ... and fill-ff; fill-55 and fill-aa, the
    // two phases of 01; fill-33, -66, -cc and -99, the four of 0011; fill-77,
    // -bb, -dd and -ee, the four of 0111; fill-0f and fill-f0.
    for (uint32_t fill :
         {0x00000000u,
          0xffffffffu,
          0x55555555u,
          0xaaaaaaaau,
          0x33333333u,
          0x66666666u,
          0xccccccccu,
          0x99999999u,
          0x77777777u,
          0xbbbbbbbbu,
          0xddddddddu,
          0xeeeeeeeeu,
          0x0f0f0f0fu,
          0xf0f0f0f0u}) {
      patterns.push_back(
          {fmt::format("fill-{:02x}", fill & 0xff), fill, WordStep::ADD});
    }
    // repeat-110: 110110110... across the payload; a 3-bit period shifts
    // against every byte and word boundary. All three phases of a lone one
    // and of a lone zero.
    for (const char* bits : {"001", "010", "100", "011", "101", "110"}) {
      patterns.push_back(
          {fmt::format("repeat-{}", bits), 0, WordStep::ADD, 0, false, bits});
    }
    patterns.push_back({"random", 0, WordStep::ADD, 0, false, "", true});
    // column-sweep-00: 00000000 ... with the bytes in packet n's columns set
    // to ff; column-sweep-ff the other way round.
    for (uint32_t fill : {0x00000000u, 0xffffffffu}) {
      patterns.push_back(
          {fmt::format("column-sweep-{:02x}", fill & 0xff),
           fill,
           WordStep::ADD,
           0,
           true});
    }
    return patterns;
  }();
  return kPatterns;
}

std::vector<size_t> payloadSizes() {
  std::vector<size_t> sizes;
  folly::splitTo<size_t>(
      ',', FLAGS_packet_integrity_payload_sizes, std::back_inserter(sizes));
  for (auto size : sizes) {
    // Room for the magic and sequence words ahead of the pattern.
    CHECK_GE(size, 8) << "payload size " << size << " is too small";
  }
  CHECK(!sizes.empty()) << "no payload sizes given";
  return sizes;
}

std::vector<DataPattern> dataPatterns() {
  if (FLAGS_packet_integrity_patterns.empty()) {
    return allDataPatterns();
  }
  std::set<std::string> wanted;
  folly::splitTo<std::string>(
      ',',
      FLAGS_packet_integrity_patterns,
      std::inserter(wanted, wanted.end()));
  std::vector<DataPattern> patterns;
  for (const auto& pattern : allDataPatterns()) {
    if (wanted.count(pattern.name)) {
      patterns.push_back(pattern);
    }
  }
  CHECK(!patterns.empty()) << "no pattern matches --packet_integrity_patterns";
  return patterns;
}

// Writes value big-endian at buf[off], dropping bytes past the end of buf.
void putBe32(std::vector<uint8_t>& buf, size_t off, uint32_t value) {
  for (size_t i = 0; i < 4 && off + i < buf.size(); ++i) {
    buf[off + i] = (value >> (24 - 8 * i)) & 0xff;
  }
}

// Reads a big-endian 32-bit word from buf[off].
uint32_t getBe32(const std::vector<uint8_t>& buf, size_t off) {
  uint32_t value = 0;
  for (size_t i = 0; i < 4; ++i) {
    value = (value << 8) | buf.at(off + i);
  }
  return value;
}

// UDP payload: kMagic (4 bytes), the sequence number (4 bytes), then the
// pattern's 32-bit words or bit repeat to len bytes. sweepPhase is the
// packet's index among its port's packets and rowBytes the buffer row size.
std::vector<uint8_t> makePayload(
    uint32_t seq,
    const DataPattern& pattern,
    size_t len,
    size_t sweepPhase,
    size_t rowBytes,
    uint64_t seed) {
  std::vector<uint8_t> payload(len);
  putBe32(payload, 0, kMagic);
  putBe32(payload, 4, seq);
  if (pattern.random) {
    std::mt19937_64 rng(seed ^ (uint64_t{seq} << 32));
    for (size_t off = 8; off < len; ++off) {
      payload[off] = rng() & 0xff;
    }
    return payload;
  }
  if (!pattern.bitRepeat.empty()) {
    const auto& bits = pattern.bitRepeat;
    size_t bit = 0;
    for (size_t off = 8; off < len; ++off) {
      uint8_t byte = 0;
      for (int b = 0; b < 8; ++b, ++bit) {
        byte = (byte << 1) | (bits[bit % bits.size()] == '1' ? 1 : 0);
      }
      payload[off] = byte;
    }
    return payload;
  }
  uint32_t word = pattern.start;
  for (size_t off = 8; off < len; off += 4) {
    putBe32(payload, off, word);
    switch (pattern.step) {
      case WordStep::ADD:
        word += pattern.increment;
        break;
      case WordStep::COMPLEMENT:
        word = ~word;
        break;
      case WordStep::ROTATE_LEFT:
        word = (word << 1) | (word >> 31);
        break;
    }
  }
  if (pattern.columnSweep) {
    // Column offsets count from the frame start; the magic number and
    // sequence stay intact so every packet is identifiable.
    uint8_t value = ~pattern.start & 0xff;
    for (size_t wireOff = kPayloadWireOffset + 8;
         wireOff < kPayloadWireOffset + len;
         ++wireOff) {
      if ((wireOff % rowBytes) % kSweepStride == sweepPhase % kSweepStride) {
        payload[wireOff - kPayloadWireOffset] = value;
      }
    }
  }
  return payload;
}

std::vector<uint8_t> toBytes(const folly::IOBuf* buf) {
  auto copy = buf->cloneCoalesced();
  return {copy->data(), copy->data() + copy->length()};
}

// Offset of the IPv6 header in an Ethernet frame, skipping VLAN tags.
std::optional<size_t> ipv6Offset(const std::vector<uint8_t>& frame) {
  size_t off = 12;
  while (off + 2 <= frame.size()) {
    uint16_t etherType = (frame[off] << 8) | frame[off + 1];
    if (etherType == static_cast<uint16_t>(ETHERTYPE::ETHERTYPE_VLAN) ||
        etherType == static_cast<uint16_t>(ETHERTYPE::ETHERTYPE_QINQ)) {
      off += EthHdr::SIZE - EthHdr::UNTAGGED_PKT_SIZE;
      continue;
    }
    if (etherType == static_cast<uint16_t>(ETHERTYPE::ETHERTYPE_IPV6)) {
      return off + 2;
    }
    return std::nullopt;
  }
  return std::nullopt;
}

const folly::MacAddress kSnakeDstMac("02:00:00:4e:50:49");
const folly::MacAddress kSnakeSrcMac("02:00:00:4e:50:48");

// Packets circulating for one data pattern.
struct Flight {
  // Expected bytes from the IPv6 header onwards, keyed by sequence number.
  std::map<uint32_t, std::vector<uint8_t>> expected;
  // Packets and frame bytes per destination IP, the unit trapped to the CPU.
  std::map<folly::IPAddressV6, int> packets;
  std::map<folly::IPAddressV6, uint64_t> bytes;
  // Packets injected so far into each loop.
  std::vector<int> loopPackets;
  // The L2 ring's packets get a new destination IP per trap batch.
  int l2Batch{0};
};

struct PatternResult {
  int injected{0};
  int received{0};
  int corrupted{0};
  int hopLimitChanged{0};
  int unknown{0};
  // Wire offsets modulo the buffer row size of every flipped byte: the
  // suspect buffer columns.
  std::set<size_t> badColumns;
};

// Copies every packet the CPU receives as raw bytes. Unlike the packet
// snooper utilities it does not parse the frame, so a corrupted header or
// length can neither abort the test nor be lost in re-serialization.
class RawPacketCollector : public PacketObserverIf {
 public:
  RawPacketCollector(SwSwitch* sw, std::string name)
      : sw_(sw), name_(std::move(name)) {
    sw_->getPacketObservers()->registerPacketObserver(this, name_);
  }
  RawPacketCollector(const RawPacketCollector&) = delete;
  RawPacketCollector& operator=(const RawPacketCollector&) = delete;
  RawPacketCollector(RawPacketCollector&&) = delete;
  RawPacketCollector& operator=(RawPacketCollector&&) = delete;

  ~RawPacketCollector() override {
    sw_->getPacketObservers()->unregisterPacketObserver(this, name_);
  }

  std::optional<std::vector<uint8_t>> waitForPacket(int timeoutSecs) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (!cv_.wait_for(lock, std::chrono::seconds(timeoutSecs), [this] {
          return !frames_.empty();
        })) {
      return std::nullopt;
    }
    auto frame = std::move(frames_.front());
    frames_.pop_front();
    return frame;
  }

 private:
  void packetReceived(const RxPacket* pkt) noexcept override {
    auto copy = pkt->buf()->cloneCoalesced();
    std::vector<uint8_t> frame(copy->data(), copy->data() + copy->length());
    {
      std::lock_guard<std::mutex> lock(mutex_);
      frames_.push_back(std::move(frame));
    }
    cv_.notify_one();
  }

  SwSwitch* sw_;
  std::string name_;
  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<std::vector<uint8_t>> frames_;
};

} // namespace

class AgentPacketIntegrityTest : public AgentHwTest {
 protected:
  // Load every front-panel port: some corruption only shows under chip-wide
  // load.
  std::optional<size_t> maxRequiredInterfacePorts() const override {
    return std::nullopt;
  }

 protected:
  std::vector<ProductionFeature> getProductionFeaturesVerified()
      const override {
    return {ProductionFeature::L3_FORWARDING, ProductionFeature::CPU_RX_TX};
  }

  // Each L2 ring port sits in two VLANs, so the RX path finds no single
  // interface for trapped ring packets; observers still get to see them.
  void setCmdLineFlagOverrides() const override {
    AgentHwTest::setCmdLineFlagOverrides();
    FLAGS_observe_rx_packets_without_interface = true;
  }

  cfg::SwitchConfig initialConfig(
      const AgentEnsemble& ensemble) const override {
    auto config = utility::onePortPerInterfaceConfig(
        ensemble.getSw(),
        ensemble.masterLogicalPortIds(),
        true /*interfaceHasSubnet*/);
    utility::setTTLZeroCpuConfig(
        ensemble.getSw()->getHwAsicTable()->getL3Asics(), config);
    if (checkSameAndGetAsicForTesting(
            ensemble.getSw()->getHwAsicTable()->getL3Asics())
            ->getSwitchType() != cfg::SwitchType::VOQ) {
      addTrapQueueBuffer(ensemble, config);
    }
    return config;
  }

  // Trapping a full ring lands every packet on the CPU's low-priority queue
  // within one lap, faster than the CPU drains it. Let that queue take a
  // large share of the buffer so none are dropped before they are compared.
  static void addTrapQueueBuffer(
      const AgentEnsemble& ensemble,
      cfg::SwitchConfig& config) {
    auto asic = checkSameAndGetAsicForTesting(
        ensemble.getSw()->getHwAsicTable()->getL3Asics());
    auto& queues = *config.cpuQueues();
    auto it = std::find_if(queues.begin(), queues.end(), [](const auto& q) {
      return *q.id() == utility::kCoppLowPriQueueId;
    });
    if (it == queues.end()) {
      cfg::PortQueue queue;
      queue.id() = utility::kCoppLowPriQueueId;
      queue.name() = "cpuQueue-low";
      queue.streamType() = utility::getCpuDefaultStreamType(asic);
      queue.scheduling() = utility::getCpuDefaultQueueScheduling(asic);
      queues.push_back(queue);
      it = std::prev(queues.end());
    }
    it->scalingFactor() = cfg::MMUScalingFactor::EIGHT;
    it->reservedBytes() = kTrapQueueReservedBytes;
  }

  // The routed loops run on a few ports; the L2 ring spans every port.
  std::vector<PortID> trafficPorts() const {
    auto ports = masterLogicalInterfacePortIds(getCurrentSwitchIdForTesting());
    size_t limit = mode_ == LoopMode::ROUTED
        ? FLAGS_packet_integrity_num_ports
        : FLAGS_packet_integrity_l2_snake_ports;
    if (limit > 0) {
      ports.resize(std::min(ports.size(), limit));
    }
    if (mode_ == LoopMode::L2_SNAKE && reverseRing_) {
      std::reverse(ports.begin(), ports.end());
    }
    return ports;
  }

  // Port i ingresses (untagged) in its own VLAN. In the L2 ring that VLAN
  // also holds port i+1, so a frame bridged out of port i+1 loops back in on
  // it and moves on to port i+2.
  std::vector<VlanID> ringVlans(const cfg::SwitchConfig& config) const {
    std::vector<VlanID> vlans;
    for (const auto& port : trafficPorts()) {
      auto it = std::find_if(
          config.ports()->begin(), config.ports()->end(), [&](const auto& p) {
            return *p.logicalID() == static_cast<int>(port);
          });
      CHECK(it != config.ports()->end()) << "no config for port " << port;
      vlans.emplace_back(*it->ingressVlan());
    }
    return vlans;
  }

  cfg::SwitchConfig baseConfig() const {
    auto config = initialConfig(*getAgentEnsemble());
    if (mode_ == LoopMode::L2_SNAKE) {
      auto ports = trafficPorts();
      CHECK_GE(ports.size(), 2) << "the L2 snake needs at least two ports";
      auto vlans = ringVlans(config);
      for (size_t i = 0; i < ports.size(); ++i) {
        cfg::VlanPort member;
        member.vlanID() = vlans[i];
        member.logicalPort() = ports[(i + 1) % ports.size()];
        member.spanningTreeState() = cfg::SpanningTreeState::FORWARDING;
        member.emitTags() = false;
        config.vlanPorts()->push_back(member);
      }
    }
    return config;
  }

  folly::IPAddressV6 loopDstIp(size_t portIdx) const {
    return folly::IPAddressV6(
        fmt::format("2620:0:1cfe:face:b10c::{:x}", portIdx + 1));
  }

  // Bridging ignores the IP, so each trap batch on the ring gets its own.
  static folly::IPAddressV6 snakeDstIp(int batch) {
    return folly::IPAddressV6(
        fmt::format("2620:0:1cfe:face:5a4e::{:x}", batch + 1));
  }

  // Routed mode loops each port on itself; the L2 ring is one loop through
  // every port.
  size_t loopCount() const {
    return mode_ == LoopMode::ROUTED ? trafficPorts().size() : 1;
  }

  std::vector<PortID> loopPorts(size_t loop) const {
    auto ports = trafficPorts();
    if (mode_ == LoopMode::ROUTED) {
      return {ports.at(loop)};
    }
    return ports;
  }

  folly::MacAddress routerMac() const {
    return getMacForFirstInterfaceWithPortsForTesting(getProgrammedState());
  }

  const HwAsic* hwAsic() const {
    return checkSameAndGetAsicForTesting(
        getSw()->getHwAsicTable()->getL3Asics());
  }

  bool isVoq() const {
    return hwAsic()->getSwitchType() == cfg::SwitchType::VOQ;
  }

  uint64_t seed() {
    if (!seed_) {
      seed_ = FLAGS_packet_integrity_seed
          ? static_cast<uint64_t>(FLAGS_packet_integrity_seed)
          : std::random_device()();
      XLOG(INFO) << "random seed " << *seed_
                 << "; repeat with --packet_integrity_seed=" << *seed_;
    }
    return *seed_;
  }

  size_t rowBytes() const {
    if (isBroadcomDnx()) {
      return kDnxSramRowBytes;
    }
    auto cell = hwAsic()->getPacketBufferUnitSize();
    return cell > 0 ? cell : kDnxSramRowBytes;
  }

  // Collecting looped packets relies on the Broadcom CPU trap path holding a
  // full batch, and the integrity checks read the Broadcom SDK; on other
  // vendors most trapped packets are lost.
  bool isBroadcom() const {
    return hwAsic()->getAsicVendor() == cfg::AsicVendor::ASIC_VENDOR_BCM;
  }

  // Broadcom DNX parts run as VOQ switches with a DNX diag shell (getreg,
  // setreg, show interrupt) and the IRE/RQP data-path CRC checkers.
  bool isBroadcomDnx() const {
    return isVoq() && isBroadcom();
  }

  // Broadcom XGS parts expose the SDKLT shells (bsh logical tables, dsh).
  bool isBroadcomXgs() const {
    return !isVoq() && isBroadcom();
  }

  // A routed loop keeps its hop limit only where TTL decrement can be
  // disabled; elsewhere it counts down to 0 and is forwarded from there.
  bool hopLimitPreserved() const {
    return mode_ == LoopMode::L2_SNAKE ||
        hwAsic()->isSupported(HwAsic::Feature::PORT_TTL_DECREMENT_DISABLE) ||
        hwAsic()->isSupported(HwAsic::Feature::NEXTHOP_TTL_DECREMENT_DISABLE);
  }

  // One /128 per port, routed back out of the same looped-back port with TTL
  // decrement disabled, so injected packets circulate until trapped.
  void setupRoutedLoops() {
    utility::EcmpSetupTargetedPorts6 ecmpHelper{
        getProgrammedState(), routerMac()};
    auto ports = trafficPorts();
    boost::container::flat_set<PortDescriptor> portDescs;
    std::vector<boost::container::flat_set<PortDescriptor>> nextHops;
    std::vector<RoutePrefixV6> prefixes;
    nextHops.reserve(ports.size());
    prefixes.reserve(ports.size());
    for (size_t i = 0; i < ports.size(); ++i) {
      portDescs.insert(PortDescriptor(ports[i]));
      nextHops.push_back({PortDescriptor(ports[i])});
      prefixes.emplace_back(loopDstIp(i), 128);
    }
    applyNewState(
        [&](const std::shared_ptr<SwitchState>& in) {
          return ecmpHelper.resolveNextHops(in, portDescs);
        },
        "resolve packet integrity loop next hops");
    auto wrapper = getSw()->getRouteUpdater();
    ecmpHelper.programRoutes(
        &wrapper,
        nextHops,
        prefixes,
        {},
        std::nullopt,
        true /*disableTTLDecrement*/);
    for (const auto& portDesc : portDescs) {
      utility::disablePortTTLDecrementIfSupported(
          getAgentEnsemble(),
          ecmpHelper.getRouterId(),
          ecmpHelper.nhop(portDesc));
    }
  }

  // Static entries in each ring VLAN: the destination MAC bridges to the next
  // port, and the source MAC is pinned to the port it arrives on so learning
  // never moves it.
  void setupL2Ring() {
    auto ports = trafficPorts();
    auto vlans = ringVlans(baseConfig());
    applyNewState(
        [&](const std::shared_ptr<SwitchState>& in) {
          auto newState = in->clone();
          for (size_t i = 0; i < ports.size(); ++i) {
            auto vlan = newState->getVlans()->getNodeIf(vlans[i]).get();
            CHECK(vlan) << "no state for vlan " << vlans[i];
            auto macTable = vlan->getMacTable().get();
            macTable = macTable->modify(&vlan, &newState);
            auto upsert = [&](folly::MacAddress mac, PortID port) {
              if (macTable->getMacIf(mac)) {
                macTable->updateEntry(
                    mac,
                    PortDescriptor(port),
                    std::nullopt,
                    MacEntryType::STATIC_ENTRY);
              } else {
                macTable->addEntry(
                    std::make_shared<MacEntry>(
                        mac,
                        PortDescriptor(port),
                        std::optional<cfg::AclLookupClass>(),
                        MacEntryType::STATIC_ENTRY));
              }
            };
            upsert(kSnakeDstMac, ports[(i + 1) % ports.size()]);
            upsert(kSnakeSrcMac, ports[i]);
          }
          return newState;
        },
        "program L2 snake ring");
  }

  void setupTraffic() {
    if (mode_ == LoopMode::ROUTED) {
      setupRoutedLoops();
    } else {
      setupL2Ring();
    }
  }

  // Applying the base config drops the trap ACLs from the previous pattern.
  void removeTraps() {
    applyNewConfig(baseConfig());
  }

  void trapToCpu(const std::vector<folly::IPAddressV6>& ips) {
    auto config = baseConfig();
    for (const auto& ip : ips) {
      utility::addTrapPacketAcl(
          hwAsic(),
          &config,
          folly::CIDRNetwork{folly::IPAddress(ip), 128},
          cfg::ToCpuAction::TRAP);
    }
    applyNewConfig(config);
  }

  // Injects count more packets into a loop and records what each should
  // look like from the IPv6 header on. Routed packets are switched from the
  // CPU into their port's loop, or on VOQ sent out of that port. L2 snake
  // packets all leave port 0 untagged and enter the ring when they loop back.
  void injectIntoLoop(
      const DataPattern& pattern,
      size_t loop,
      int count,
      uint32_t& nextSeq,
      Flight& flight) {
    auto ports = trafficPorts();
    bool routed = mode_ == LoopMode::ROUTED;
    auto dstMac = routed ? routerMac() : kSnakeDstMac;
    auto srcMac = routed
        ? utility::MacAddressGenerator().get(dstMac.u64HBO() + 1)
        : kSnakeSrcMac;
    auto switchId = getCurrentSwitchIdForTesting();
    auto sizes = payloadSizes();
    // VOQ switches cannot switch CPU packets into the pipeline, so routed
    // packets leave the loop's own port untagged and are routed on loopback.
    bool voq = isVoq();
    for (int k = 0; k < count; ++k) {
      auto seq = nextSeq++;
      size_t n = flight.loopPackets[loop]++;
      if (!routed &&
          flight.bytes[snakeDstIp(flight.l2Batch)] >=
              static_cast<uint64_t>(FLAGS_packet_integrity_trap_batch_bytes)) {
        ++flight.l2Batch;
      }
      auto dstIp = routed ? loopDstIp(loop) : snakeDstIp(flight.l2Batch);
      size_t len = sizes[(loop + n) % sizes.size()];
      if (pattern.random) {
        // Every length from a minimum frame to the largest size given.
        auto maxLen = *std::max_element(sizes.begin(), sizes.end());
        std::mt19937_64 rng(seed() + seq);
        len = kMinRandomPayload + rng() % (maxLen - kMinRandomPayload + 1);
      }
      auto txPacket = utility::makeUDPTxPacket(
          getSw(),
          routed && !voq ? std::optional<VlanID>(getVlanIDForTx())
                         : std::nullopt,
          srcMac,
          dstMac,
          folly::IPAddressV6(kTestSrcIpV6),
          dstIp,
          kTestSrcPort,
          kTestDstPort,
          0 /*dscp*/,
          kHopLimit,
          makePayload(seq, pattern, len, n, rowBytes(), seed()));
      auto frame = toBytes(txPacket->buf());
      auto l3Off = ipv6Offset(frame);
      CHECK(l3Off.has_value()) << "injected frame is not IPv6";
      flight.expected.emplace(
          seq, std::vector<uint8_t>(frame.begin() + *l3Off, frame.end()));
      flight.packets[dstIp]++;
      flight.bytes[dstIp] += frame.size();
      std::optional<PortDescriptor> outPort;
      if (!routed) {
        outPort = PortDescriptor(ports[0]);
      } else if (voq) {
        outPort = PortDescriptor(ports[loop]);
      }
      getAgentEnsemble()->sendPacketAsync(
          std::move(txPacket), outPort, std::nullopt, switchId);
    }
  }

  Flight injectPackets(const DataPattern& pattern, uint32_t& nextSeq) {
    Flight flight;
    flight.loopPackets.assign(loopCount(), 0);
    for (size_t loop = 0; loop < loopCount(); ++loop) {
      injectIntoLoop(
          pattern,
          loop,
          FLAGS_packet_integrity_pkts_per_port * loopPorts(loop).size(),
          nextSeq,
          flight);
    }
    return flight;
  }

  // Share of line rate each port sent over at least secs, timed by the
  // stats' own timestamps, counting the preamble and inter-packet gap its
  // byte counter leaves out. pkts, if given, gets the packets each port sent.
  std::map<PortID, double> sampleLineRates(
      const std::vector<PortID>& ports,
      int secs,
      std::map<PortID, uint64_t>* pkts = nullptr) {
    auto start = getLatestPortStats(ports);
    std::this_thread::sleep_for(std::chrono::seconds(secs));
    std::map<PortID, HwPortStats> end;
    WITH_RETRIES({
      end = getLatestPortStats(ports);
      for (const auto& port : ports) {
        EXPECT_EVENTUALLY_GE(
            *end.at(port).timestamp_() - *start.at(port).timestamp_(), secs);
      }
    });
    std::map<PortID, double> pct;
    for (const auto& port : ports) {
      const auto& s0 = start.at(port);
      const auto& s1 = end.at(port);
      auto sent = utility::getPortOutPkts(s1) - utility::getPortOutPkts(s0);
      auto bytes =
          (*s1.outBytes_() - *s0.outBytes_()) + kWireOverheadBytes * sent;
      auto elapsed = *s1.timestamp_() - *s0.timestamp_();
      double speedMbps = static_cast<int>(
          getProgrammedState()->getPorts()->getNodeIf(port)->getSpeed());
      pct[port] = speedMbps > 0 && elapsed > 0
          ? bytes * 8.0 / elapsed / (speedMbps * 1e6) * 100
          : 0;
      if (pkts) {
        (*pkts)[port] = sent;
      }
    }
    return pct;
  }

  // The slowest port of each loop, as a share of what the loop can carry: a
  // ring runs no faster than its lowest-speed port, so its faster ports never
  // reach their own line rate.
  std::vector<double> loopRatePct(const std::map<PortID, double>& pct) const {
    auto ports = getProgrammedState()->getPorts();
    auto speed = [&](const PortID& port) {
      return static_cast<double>(ports->getNodeIf(port)->getSpeed());
    };
    std::vector<double> rates;
    for (size_t loop = 0; loop < loopCount(); ++loop) {
      auto members = loopPorts(loop);
      double loopSpeed = std::max(
          std::ranges::min(members | std::views::transform(speed)), 1.0);
      auto loopShare = [&](const PortID& port) {
        return pct.at(port) * speed(port) / loopSpeed;
      };
      double slowest =
          std::ranges::min(members | std::views::transform(loopShare));
      rates.push_back(std::min(slowest, 100.0));
    }
    return rates;
  }

  std::vector<double> measureLoopRates(int secs) {
    return loopRatePct(sampleLineRates(trafficPorts(), secs));
  }

  // Some corruption only shows when the buffers are full, so a loop below
  // the target rate gets packets in proportion to its shortfall, until it
  // reaches the rate, hits the per-port cap or stops getting faster. Packets
  // beyond what the loop can carry only queue; on chips with external buffer
  // memory they spill to it and slow the loop down.
  void
  fillLoops(const DataPattern& pattern, uint32_t& nextSeq, Flight& flight) {
    if (FLAGS_packet_integrity_target_line_rate_pct <= 0) {
      return;
    }
    double target = FLAGS_packet_integrity_target_line_rate_pct;
    std::vector<double> lastRates(loopCount(), -1);
    std::vector<bool> growing(loopCount(), true);
    while (true) {
      auto rates = measureLoopRates(kRateWindowSecs);
      bool added = false;
      for (size_t loop = 0; loop < rates.size(); ++loop) {
        int cap =
            FLAGS_packet_integrity_max_pkts_per_port * loopPorts(loop).size();
        int have = flight.loopPackets[loop];
        if (lastRates[loop] >= 0 && rates[loop] <= lastRates[loop] + 1) {
          growing[loop] = false;
        }
        lastRates[loop] = rates[loop];
        if (rates[loop] >= target || have >= cap || !growing[loop]) {
          continue;
        }
        // At least 5% more, so a loop that can still speed up shows it.
        double shortfall = target / std::max(rates[loop], 1.0) - 1;
        int more = std::clamp(
            static_cast<int>(std::ceil(have * std::max(shortfall * 1.2, 0.05))),
            1,
            have);
        injectIntoLoop(
            pattern, loop, std::min(more, cap - have), nextSeq, flight);
        added = true;
      }
      if (!added) {
        break;
      }
    }
    auto [fewest, most] = std::minmax_element(
        flight.loopPackets.begin(), flight.loopPackets.end());
    XLOG(INFO) << fmt::format(
        "pattern {}: loops filled with {} to {} packets",
        pattern.name,
        *fewest,
        *most);
  }

  // Under full load the diag shell sometimes returns nothing, so retry until
  // the output carries the expected text.
  std::string diagRead(const std::string& command, const std::string& expect) {
    std::string out;
    for (int attempt = 0; attempt < 5; ++attempt) {
      out = diagCommand(command);
      if (out.find(expect) != std::string::npos) {
        return out;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    XLOG(ERR) << "'" << command << "' returned nothing usable; last output:\n"
              << out.substr(0, 2000);
    return "";
  }

  // Side-by-side hex of what was sent and what came back, from the IPv6
  // header on; rows with a flipped byte are marked.
  void dumpPacket(
      uint32_t seq,
      const std::vector<uint8_t>& sent,
      const std::vector<uint8_t>& received) {
    constexpr size_t kRow = 16;
    XLOG(ERR) << fmt::format(
        "seq {} hex dump, {} bytes from wire offset {} (IPv6 header); the hop "
        "limit at wire offset {} changes on every routed pass",
        seq,
        sent.size(),
        kL3WireOffset,
        kL3WireOffset + kIpv6HopLimitOffset);
    for (size_t row = 0; row < sent.size(); row += kRow) {
      std::string sentHex;
      std::string recvHex;
      bool differs = false;
      for (size_t i = row; i < row + kRow && i < sent.size(); ++i) {
        sentHex += fmt::format("{:02x} ", sent[i]);
        recvHex += fmt::format("{:02x} ", received[i]);
        differs |= i != kIpv6HopLimitOffset && sent[i] != received[i];
      }
      XLOG(ERR) << fmt::format(
          "seq {} wire {:05}: sent {:<48}| recv {:<48}{}",
          seq,
          kL3WireOffset + row,
          sentHex,
          recvHex,
          differs ? "<<" : "");
    }
  }

  // Lets the packets circulate for the soak time, then requires every loop to
  // have carried traffic at the target share of line rate.
  void soak() {
    auto ports = trafficPorts();
    std::map<PortID, uint64_t> sent;
    auto pct = sampleLineRates(ports, FLAGS_packet_integrity_soak_secs, &sent);
    // A loop that carried nothing put its packets through no buffers, so a
    // clean compare on it would prove nothing.
    for (const auto& port : ports) {
      auto pkts = sent.at(port);
      XLOG(DBG2) << fmt::format(
          "port {} looped {} pkts at {:.1f}% of line rate",
          static_cast<int>(port),
          pkts,
          pct.at(port));
      EXPECT_GT(pkts, 0) << "loop on port " << port
                         << " carried no traffic, so it tested nothing";
    }
    auto [slowest, fastest] = std::minmax_element(
        pct.begin(), pct.end(), [](const auto& a, const auto& b) {
          return a.second < b.second;
        });
    XLOG(INFO) << fmt::format(
        "soak line rate: slowest port {} at {:.1f}%, fastest {:.1f}%",
        static_cast<int>(slowest->first),
        slowest->second,
        fastest->second);
    for (const auto& [port, rate] : pct) {
      if (rate < FLAGS_packet_integrity_target_line_rate_pct) {
        XLOG(WARN) << fmt::format(
            "port {} looped at {:.1f}% of line rate, below the {}% target",
            static_cast<int>(port),
            rate,
            FLAGS_packet_integrity_target_line_rate_pct);
      }
    }
  }

  void comparePacket(
      const std::vector<uint8_t>& frame,
      const std::map<uint32_t, std::vector<uint8_t>>& expected,
      std::set<uint32_t>& seen,
      PatternResult& result) {
    auto l3Off = ipv6Offset(frame);
    size_t magicOff = kMagicL3Offset;
    if (!l3Off.has_value() || frame.size() < *l3Off + magicOff + 8) {
      result.unknown++;
      return;
    }
    std::vector<uint8_t> l3(frame.begin() + *l3Off, frame.end());
    if (getBe32(l3, magicOff) != kMagic) {
      result.unknown++;
      return;
    }
    auto seq = getBe32(l3, magicOff + 4);
    auto it = expected.find(seq);
    if (it == expected.end() || !seen.insert(seq).second) {
      // A flipped sequence number lands here too; count it as unknown.
      result.unknown++;
      return;
    }
    result.received++;
    const auto& want = it->second;
    if (l3.size() < want.size()) {
      result.corrupted++;
      XLOG(ERR) << "seq " << seq << " truncated: " << l3.size() << " < "
                << want.size() << " bytes";
      return;
    }
    // Bridging leaves the MACs as sent, so on the L2 ring they are compared
    // too. Routing rewrites them on every pass.
    if (mode_ == LoopMode::L2_SNAKE) {
      auto gotDst = folly::MacAddress::fromBinary({frame.data(), 6});
      auto gotSrc = folly::MacAddress::fromBinary({frame.data() + 6, 6});
      if (gotDst != kSnakeDstMac || gotSrc != kSnakeSrcMac) {
        result.corrupted++;
        XLOG(ERR) << "seq " << seq << " MACs changed: dst " << gotDst
                  << " (sent " << kSnakeDstMac << ") src " << gotSrc
                  << " (sent " << kSnakeSrcMac << ")";
        return;
      }
    }
    if (l3[kIpv6HopLimitOffset] != want[kIpv6HopLimitOffset]) {
      result.hopLimitChanged++;
    }
    int flippedBits = 0;
    std::optional<size_t> firstBad;
    for (size_t i = 0; i < want.size(); ++i) {
      if (i == kIpv6HopLimitOffset) {
        continue;
      }
      if (auto diff = l3[i] ^ want[i]) {
        flippedBits += __builtin_popcount(diff);
        if (!firstBad) {
          firstBad = i;
        }
        auto wireOff = kL3WireOffset + i;
        result.badColumns.insert(wireOff % rowBytes());
        XLOG(ERR) << fmt::format(
            "seq {} wire offset {} (column {}): expected {:#04x} got {:#04x} "
            "xor {:#04x}",
            seq,
            wireOff,
            wireOff % rowBytes(),
            want[i],
            l3[i],
            diff);
      }
    }
    if (firstBad) {
      result.corrupted++;
      XLOG(ERR) << "seq " << seq << " corrupted: " << flippedBits
                << " bit(s) flipped, first at wire offset "
                << kL3WireOffset + *firstBad;
      if (hexDumpsLeft_ > 0) {
        --hexDumpsLeft_;
        dumpPacket(seq, want, l3);
      }
    }
  }

  // Destination IPs grouped so that each group's packets fit the CPU queue
  // when trapped together.
  static std::vector<std::vector<folly::IPAddressV6>> trapBatches(
      const Flight& flight) {
    std::vector<std::vector<folly::IPAddressV6>> batches;
    uint64_t batchBytes = 0;
    for (const auto& [ip, bytes] : flight.bytes) {
      if (batches.empty() ||
          batchBytes + bytes >
              static_cast<uint64_t>(FLAGS_packet_integrity_trap_batch_bytes)) {
        batches.emplace_back();
        batchBytes = 0;
      }
      batches.back().push_back(ip);
      batchBytes += bytes;
    }
    return batches;
  }

  PatternResult runPattern(const DataPattern& pattern, uint32_t& nextSeq) {
    removeTraps();
    PatternResult result;
    hexDumpsLeft_ = kHexDumpPackets;
    auto checkersBefore = isBroadcomDnx() ? datapathCheckers()
                                          : std::map<std::string, uint64_t>{};
    // On XGS the SDK counters are read around each pattern, so an error is
    // tied to the data that raised it.
    auto serBefore = serStats();
    auto interruptsBefore =
        isBroadcomDnx() ? interruptCounts() : xgsInterruptCounts();
    RawPacketCollector collector(
        getSw(), fmt::format("packet-integrity-{}", pattern.name));
    std::set<uint32_t> seen;
    size_t trapBatchCount = 0;
    auto collect = [&](const Flight& flight) {
      result.injected += flight.expected.size();
      auto batches = trapBatches(flight);
      trapBatchCount += batches.size();
      for (const auto& batch : batches) {
        int want = 0;
        for (const auto& ip : batch) {
          want += flight.packets.at(ip);
        }
        trapToCpu(batch);
        auto seenBefore = seen.size();
        while (seen.size() - seenBefore < static_cast<size_t>(want)) {
          auto frame = collector.waitForPacket(kCollectIdleSecs);
          if (!frame.has_value()) {
            break;
          }
          comparePacket(*frame, flight.expected, seen, result);
        }
      }
      removeTraps();
      // Duplicates still in flight when the traps came off are counted too.
      while (auto frame = collector.waitForPacket(1)) {
        comparePacket(*frame, flight.expected, seen, result);
      }
    };

    auto flight = injectPackets(pattern, nextSeq);
    fillLoops(pattern, nextSeq, flight);
    soak();
    collect(flight);
    XLOG(INFO) << fmt::format(
        "pattern {}: injected {} received {} corrupted {} unknown {} "
        "hop-limit-changed {} trap-batches {}{}",
        pattern.name,
        result.injected,
        result.received,
        result.corrupted,
        result.unknown,
        result.hopLimitChanged,
        trapBatchCount,
        result.badColumns.empty() ? ""
                                  : fmt::format(
                                        " flipped columns (offset mod {}) {}",
                                        rowBytes(),
                                        folly::join(",", result.badColumns)));

    if (isBroadcomDnx()) {
      verifyDatapathCheckersQuiet(
          checkersBefore,
          datapathCheckers(),
          fmt::format("grew during pattern {}", pattern.name));
    }
    auto when = fmt::format("during pattern {}", pattern.name);
    if (!interruptsBefore.empty()) {
      recordInterrupts(
          interruptsBefore,
          isBroadcomDnx() ? interruptCounts() : xgsInterruptCounts(),
          pattern.name);
    }
    if (isBroadcomXgs()) {
      verifySerStatsClean(serBefore, serStats(), when);
      verifyXgsHealth(when);
    }
    return result;
  }

  // Runs one command in an SDK shell (bsh: logical tables, dsh: debug) and
  // returns its output; empty if the diag shell is unavailable. The one-shot
  // -c form keeps the agent's diag shell at its own prompt.
  std::string sdkShell(const std::string& shell, const std::string& command) {
    return runDiag(fmt::format("{} -c \"{}\"\n", shell, command));
  }

  // Runs one diag shell command; empty if it fails. Another diag shell
  // client holds the lock for its whole session, plus up to
  // --diag_shell_read_timeout_ms after it disconnects, so a busy lock is
  // retried instead of reported as no output.
  std::string runDiag(const std::string& input) {
    static constexpr std::string_view kLockBusy =
        "Unable to acquire diag shell lock";
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::seconds(FLAGS_packet_integrity_diag_lock_wait_secs);
    for (int attempt = 1;; ++attempt) {
      std::string out;
      try {
        runDiagOnce(input, out);
        if (attempt > 1) {
          XLOG(INFO) << "diag shell lock acquired after " << attempt
                     << " attempts";
        }
        return out;
      } catch (const std::exception& ex) {
        std::string_view what = ex.what();
        if (what.find(kLockBusy) == std::string_view::npos ||
            std::chrono::steady_clock::now() >= deadline) {
          XLOG(WARN) << "diag command '" << folly::rtrimWhitespace(input)
                     << "' failed after " << attempt << " attempts: " << what;
          return "";
        }
        if (attempt == 1) {
          XLOG(WARN) << "diag shell lock held by another client; retrying "
                     << "for up to "
                     << FLAGS_packet_integrity_diag_lock_wait_secs << "s";
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
  }

  // AgentEnsemble::runDiagCommand logs and drops a multi-switch diagCmd
  // error, which would hide a busy lock as empty output, so the hw agent
  // client is called directly there.
  void runDiagOnce(const std::string& input, std::string& out) {
    if (!FLAGS_multi_switch) {
      getAgentEnsemble()->runDiagCommand(
          input, out, getCurrentSwitchIdForTesting());
      return;
    }
    ClientInformation clientInfo;
    clientInfo.username() = "agent_ensemble";
    clientInfo.hostname() = "agent_ensemble";
    folly::fbstring result;
    getSw()
        ->getHwSwitchThriftClientTable()
        ->getClient(getCurrentSwitchIdForTesting())
        ->sync_diagCmd(
            result,
            input,
            clientInfo,
            0 /* serverTimeoutMsecs */,
            false /* bypassFilter */);
    out = result.toStdString();
  }

  // The diag shell prints its banner after the first command is sent, into
  // that command's output; consume it before any output is parsed.
  void drainDiagShellBanner() {
    if (bannerDrained_) {
      return;
    }
    bannerDrained_ = true;
    for (int i = 0; i < 2; ++i) {
      XLOG(DBG2) << "diag shell banner: " << diagCommand("");
    }
  }

  std::string diagCommand(const std::string& command) {
    return runDiag(command + "\n");
  }

  // Q3D has 8 IRE blocks, Q4D 16.
  int ireCount() {
    if (!ireCount_) {
      static const re2::RE2 kInstance(R"(IRE_FORCE_CRC_ERROR\.IRE(\d+)\[)");
      auto out = diagRead("getreg IRE_FORCE_CRC_ERROR", "IRE_FORCE_CRC_ERROR.");
      re2::StringPiece input(out);
      int count = 0;
      int instance = 0;
      while (re2::RE2::FindAndConsume(&input, kInstance, &instance)) {
        count = std::max(count, instance + 1);
      }
      CHECK_GT(count, 0) << "cannot read IRE_FORCE_CRC_ERROR to count IREs";
      ireCount_ = count;
      XLOG(INFO) << "IRE blocks: " << *ireCount_;
    }
    return *ireCount_;
  }

  // Interrupt IDs differ per DNX chip but names do not, so the watched
  // interrupts are found by name in the SDK's interrupt table: {id, instances}
  // per match.
  std::vector<std::pair<int, int>> interruptsNamed(const re2::RE2& names) {
    std::map<std::string, std::pair<int, int>> found;
    static const re2::RE2 kRow(
        R"(^\|\s*([A-Za-z0-9_]+)\[(\d+)\]\s*\|\s*(\d+)\s*\|)");
    auto out = diagRead("show interrupt all", "Count");
    std::istringstream stream(out);
    std::string line;
    while (std::getline(stream, line)) {
      std::string name;
      int instance = 0;
      int id = 0;
      if (re2::RE2::PartialMatch(line, kRow, &name, &instance, &id) &&
          re2::RE2::FullMatch(name, names)) {
        auto& entry = found[name];
        entry.first = id;
        entry.second = std::max(entry.second, instance + 1);
      }
    }
    std::vector<std::pair<int, int>> interrupts;
    for (const auto& [name, idAndInstances] : found) {
      XLOG(DBG2) << "watching interrupt " << name << " id "
                 << idAndInstances.first;
      interrupts.push_back(idAndInstances);
    }
    EXPECT_FALSE(interrupts.empty())
        << "no watched interrupts found in the interrupt table";
    return interrupts;
  }

  // Data-path checkers. Each pairs a CRC generator and checker around one
  // stage of the data path; they count but never drop, so the test has to
  // read them.
  void enableDatapathChecks() {
    verifyIreDatapathCrcEnabled();
    // Interrupts SAI reports as switch events, counted in hwAsicErrors:
    // RQP reassembly, DDP DRAM CRC/ECC, IPS, IRE data-path CRC, NBU TX CRC.
    static const re2::RE2 kWatched(
        "IPS_QueueEnteredDel|IRE_ErrorDataPathCrc|NBU_CrcTxChkErrInt|"
        "RQP_PACKET_REASSEMBLY_(Cdc[A-Za-z0-9]*|Cup[A-Za-z0-9]*|CrcErr)|"
        "DDP_EXT_MEM_ERR_[A-Za-z0-9_]*");
    auto interrupts = interruptsNamed(kWatched);
    for (const auto& [id, instances] : interrupts) {
      for (int p = 0; p < instances; ++p) {
        diagCommand(fmt::format("intr enable id={} p={}", id, p));
      }
    }
  }

  // The SDK enables the IRE data-path CRC check at init, one bit per
  // reassembly context of each port that supports it, so the mask depends on
  // the port map. An IRE whose mask is 0 has the check off and would count
  // nothing.
  void verifyIreDatapathCrcEnabled() {
    static const re2::RE2 kLine(
        R"(IRE_DATA_PATH_CRC_CONFIG\.IRE(\d+)\[[^\]]*\]=(0x[0-9a-fA-F]+|\d+))");
    // Only some chips expose the enable mask; the others have no switch.
    if (diagCommand("getreg IRE_DATA_PATH_CRC_CONFIG.IRE0")
            .find("does not appear to be in the device") != std::string::npos) {
      XLOG(INFO) << "chip has no IRE_DATA_PATH_CRC_CONFIG; nothing to check";
      return;
    }
    for (int ire = 0; ire < ireCount(); ++ire) {
      auto reg = fmt::format("IRE_DATA_PATH_CRC_CONFIG.IRE{}", ire);
      auto out = diagRead("getreg " + reg, reg + "[");
      re2::StringPiece input(out);
      int instance = 0;
      std::string value;
      std::optional<std::string> mask;
      while (re2::RE2::FindAndConsume(&input, kLine, &instance, &value)) {
        if (instance == ire) {
          mask = value;
        }
      }
      if (!mask) {
        ADD_FAILURE() << reg << " unreadable:\n" << out.substr(0, 2000);
        continue;
      }
      auto digits = mask->rfind("0x", 0) == 0 ? mask->substr(2) : *mask;
      bool enabled = digits.find_first_not_of('0') != std::string::npos;
      XLOG(INFO) << reg << " DATA_PATH_CRC_ENABLE=" << *mask;
      EXPECT_TRUE(enabled) << reg << " has the data-path CRC check disabled";
    }
  }

  // Error count of every instance of each checker register, keyed REG.INST:
  // the sum of its *ERR* fields, or the raw value if it has none. Q4D packs
  // packet counts into RQP_CRC_DEBUG_COUNTERS, past 64 bits once traffic runs.
  // The registers a chip has are found on the first read; after that each
  // must read back, so a busy diag shell cannot pass as a clean checker.
  std::map<std::string, uint64_t> datapathCheckers() {
    static const std::vector<std::string> kRegisters{
        "IRE_DATA_PATH_CRC_ERROR_COUNTER", // NBU->IRE (RX)
        "RQP_CRC_DEBUG_COUNTERS", // ingress SRAM->egress reassembly
        "NBU_CRC_TX_RX_CONTROL", // egress->NBU (TX), counter + sticky flag
        "NBU_RX_TOTAL_PKT_WITH_ERR_COUNTER",
        "DDP_BUFF_CRC_ERR_CNT",
        "DDP_CRC_ERR_DEL_BDB_CNT",
        "DDP_CPYDAT_CRC_ERR_DEL_BDB_CNT",
    };
    static const re2::RE2 kLine(
        R"(([A-Z0-9_]+\.[A-Z]+[0-9]+)\[[^\]]*\]=(0x[0-9a-fA-F]+|\d+))"
        R"((?::\s*<([^>]*)>)?)");
    static const re2::RE2 kField(R"(([A-Z0-9_]+)=(0x[0-9a-fA-F]+|\d+))");
    bool probing = !checkerRegisters_.has_value();
    if (probing) {
      checkerRegisters_.emplace();
    }
    const auto& registers = probing ? kRegisters : *checkerRegisters_;
    std::map<std::string, uint64_t> values;
    for (const auto& reg : registers) {
      auto out = probing ? diagCommand("getreg " + reg)
                         : diagRead("getreg " + reg, reg + ".");
      re2::StringPiece input(out);
      std::string name;
      std::string raw;
      std::string fields;
      size_t found = 0;
      while (re2::RE2::FindAndConsume(&input, kLine, &name, &raw, &fields)) {
        if (name.rfind(reg + ".", 0) != 0) {
          continue;
        }
        try {
          std::optional<uint64_t> errors;
          re2::StringPiece fieldInput(fields);
          std::string field;
          std::string value;
          while (
              re2::RE2::FindAndConsume(&fieldInput, kField, &field, &value)) {
            if (field.find("ERR") != std::string::npos) {
              errors = errors.value_or(0) + std::stoull(value, nullptr, 0);
            }
          }
          values[name] = errors ? *errors : std::stoull(raw, nullptr, 0);
          ++found;
        } catch (const std::out_of_range&) {
          XLOG(WARN) << name << " wider than 64 bits, skipped";
        }
      }
      if (probing && found > 0) {
        checkerRegisters_->push_back(reg);
      }
      if (found == 0) {
        if (probing) {
          XLOG(INFO) << reg << " not on this chip";
        } else {
          ADD_FAILURE() << reg << " unreadable:\n" << out.substr(0, 2000);
        }
      }
    }
    if (probing) {
      EXPECT_FALSE(checkerRegisters_->empty())
          << "no data-path checker register readable";
    }
    return values;
  }

  // Some checkers clear on read: a read of 0 after a non-zero one is the
  // clear, any other change is a new error.
  void verifyDatapathCheckersQuiet(
      const std::map<std::string, uint64_t>& before,
      const std::map<std::string, uint64_t>& after,
      const std::string& when) {
    for (const auto& [reg, valueBefore] : before) {
      auto it = after.find(reg);
      if (it == after.end()) {
        ADD_FAILURE() << reg << " unreadable " << when;
        continue;
      }
      EXPECT_TRUE(it->second == valueBefore || it->second == 0) << fmt::format(
          "{} went {:#x} -> {:#x} {}", reg, valueBefore, it->second, when);
    }
  }

  // Count of every interrupt the SDK tracks, keyed NAME[INSTANCE]; this
  // covers blocks FBOSS does not map into hwAsicErrors.
  std::map<std::string, uint64_t> interruptCounts() {
    std::map<std::string, uint64_t> counts;
    auto out = diagRead("show interrupt all", "Count");
    static const re2::RE2 kName(R"([A-Za-z0-9_]+\[\d+\])");
    std::optional<size_t> countColumn;
    std::istringstream stream(out);
    std::string line;
    while (std::getline(stream, line)) {
      if (line.empty() || line[0] != '|') {
        continue;
      }
      std::vector<std::string> cells;
      folly::split('|', line, cells);
      for (auto& cell : cells) {
        cell = folly::trimWhitespace(cell).str();
      }
      if (!countColumn) {
        auto it = std::find(cells.begin(), cells.end(), "Count");
        if (it != cells.end()) {
          countColumn = it - cells.begin();
        }
        continue;
      }
      if (cells.size() <= *countColumn || cells.size() < 2 ||
          !re2::RE2::FullMatch(cells[1], kName) ||
          cells[*countColumn].empty() ||
          !std::all_of(
              cells[*countColumn].begin(),
              cells[*countColumn].end(),
              [](char c) {
                return std::isdigit(static_cast<unsigned char>(c));
              })) {
        continue;
      }
      counts[cells[1]] = std::stoull(cells[*countColumn]);
    }
    if (counts.empty()) {
      ADD_FAILURE() << "interrupt counts unavailable:\n" << out.substr(0, 2000);
    } else {
      XLOG(INFO) << "interrupt counts: " << counts.size() << " read";
    }
    return counts;
  }

  // Each interrupt that fired is kept for the end-of-test list. One that is
  // not known to fire on a healthy chip fails the test, with its name first
  // in the message so the failure can be tracked per interrupt.
  void recordInterrupts(
      const std::map<std::string, uint64_t>& before,
      const std::map<std::string, uint64_t>& after,
      const std::string& patternName) {
    auto when = fmt::format("during pattern {}", patternName);
    for (const auto& [name, countBefore] : before) {
      if (!after.count(name)) {
        ADD_FAILURE() << "interrupt " << name << " missing " << when;
      }
    }
    for (const auto& [name, countAfter] : after) {
      auto it = before.find(name);
      auto countBefore = it == before.end() ? 0 : it->second;
      if (countAfter <= countBefore) {
        continue;
      }
      bool known = isKnownInterrupt(name);
      firedInterrupts_.push_back(
          fmt::format(
              "{} went {} -> {} {}{}",
              name,
              countBefore,
              countAfter,
              when,
              known ? "" : " (UNKNOWN)"));
      if (!known) {
        ++unknownInterrupts_;
        ADD_FAILURE() << "unknown interrupt " << name << " went " << countBefore
                      << " -> " << countAfter << " " << when;
      }
    }
  }

  // Interrupts that fire on healthy chips during this test. Add one here once
  // it is shown to be benign.
  bool isKnownInterrupt(const std::string& name) const {
    static const re2::RE2 kXgs(
        // CPU packet DMA, from injected and trapped packets.
        R"(main:PktDma\d+|)"
        // SBUS DMA, from counter collection.
        R"(main:SbusDma\d+|)"
        // A learn event on the first routed packets (TH5, TH6), and the chip
        // summary bit raised with it.
        R"(chip:IpLearn0|main:ChipIntr0)");
    static const re2::RE2 kDnx(
        // Event FIFO status, not an error (Q4D).
        R"(EPF_GvaEventFifoNotEmpty\[\d+\])");
    return re2::RE2::FullMatch(name, isBroadcomDnx() ? kDnx : kXgs);
  }

  // XGS interrupt counters per GROUP:NAME from the SDK debug shell, such as
  // db:IdbObmEccErr0, mmu:GlbPErr, MorErr:IPMORBufOverflow or
  // port:ClmacRx1bErr. Most ECC interrupts also reach SER_STATS; buffer
  // overflows, MOR buffer errors and MAC FIFO ECC errors reach no FBOSS
  // counter. Empty if the check is off or the output did not parse.
  std::map<std::string, uint64_t> xgsInterruptCounts() {
    std::map<std::string, uint64_t> counts;
    if (!FLAGS_packet_integrity_check_xgs_interrupts || !isBroadcomXgs()) {
      return counts;
    }
    static const re2::RE2 kLine(
        R"(^\s*([A-Za-z0-9_]+:[A-Za-z0-9_]+)\s+(\d+)(?:\s|$))");
    // NonZero=0 lists every counter, so a good read is never empty.
    for (int attempt = 0; attempt < 3 && counts.empty(); ++attempt) {
      auto out = sdkShell("dsh", "intr show NonZero=0");
      std::istringstream lines(out);
      std::string line;
      while (std::getline(lines, line)) {
        std::string name;
        uint64_t count = 0;
        if (re2::RE2::PartialMatch(line, kLine, &name, &count)) {
          counts[name] = count;
        }
      }
      if (counts.empty()) {
        XLOG(WARN) << "intr show returned nothing usable:\n"
                   << out.substr(0, 2000);
      }
    }
    EXPECT_FALSE(counts.empty()) << "XGS interrupt counts unavailable";
    XLOG(INFO) << "XGS interrupt counts: " << counts.size() << " read";
    return counts;
  }

  // DNX positive control: arm a CRC error on the next packet each IRE writes to
  // SRAM, send a burst around the ring and require RQP to count it at egress
  // reassembly. A checker that cannot fire would make the clean readings
  // above meaningless. The force lands downstream of the IRE data-path
  // checker, which has no force of its own, so only RQP can see it.
  void verifySramCrcCheckerFires(uint32_t& nextSeq) {
    auto before = datapathCheckers();
    auto disarm = [this]() {
      for (int ire = 0; ire < ireCount(); ++ire) {
        diagCommand(
            fmt::format(
                "setreg IRE_FORCE_CRC_ERROR.IRE{} FORCE_CRC_ERROR_ON_CRC=0",
                ire));
      }
    };
    std::map<std::string, uint64_t> after;
    Flight flight;
    {
      SCOPE_EXIT {
        disarm();
      };
      for (int ire = 0; ire < ireCount(); ++ire) {
        diagCommand(
            fmt::format(
                "setreg IRE_FORCE_CRC_ERROR.IRE{} FORCE_CRC_ERROR_ON_CRC=1",
                ire));
      }
      removeTraps();
      flight = injectPackets(dataPatterns().front(), nextSeq);
      std::this_thread::sleep_for(std::chrono::seconds(1));
      after = datapathCheckers();
    }
    std::vector<folly::IPAddressV6> ips;
    ips.reserve(flight.packets.size());
    for (const auto& [ip, _] : flight.packets) {
      ips.push_back(ip);
    }
    trapToCpu(ips);
    std::this_thread::sleep_for(std::chrono::seconds(1));
    removeTraps();
    std::vector<std::string> fired;
    for (const auto& [reg, value] : after) {
      if (reg.rfind("RQP_CRC_DEBUG_COUNTERS.", 0) == 0 && value != 0 &&
          value != before[reg]) {
        fired.push_back(reg);
      }
    }
    XLOG(INFO) << "forced CRC errors counted by: " << folly::join(",", fired);
    EXPECT_FALSE(fired.empty())
        << "RQP CRC checker did not count forced SRAM CRC errors";
  }

  // TOTAL_ERR_CNT per SER block (MMU, IPIPE, EPIPE, ...) from the SDK.
  // Empty if the diag shell is unavailable or its output did not parse.
  std::map<std::string, uint64_t> serStats() {
    std::map<std::string, uint64_t> stats;
    if (!FLAGS_packet_integrity_check_ser_stats || !isBroadcomXgs()) {
      return stats;
    }
    std::string table = sdkShell("bsh", "lt SER_STATS traverse -l");
    // Each entry lists its counters first, then RECOVERY_TYPE and BLK_TYPE.
    static const re2::RE2 kTotal(R"(TOTAL_ERR_CNT=(?:0x[0-9a-f]+\()?(\d+))");
    static const re2::RE2 kRecovery(R"(RECOVERY_TYPE=(\w+))");
    static const re2::RE2 kBlock(R"(BLK_TYPE=(\w+))");
    std::istringstream lines(table);
    std::string line;
    uint64_t total = 0;
    std::string recovery;
    while (std::getline(lines, line)) {
      uint64_t value = 0;
      std::string word;
      if (re2::RE2::PartialMatch(line, kTotal, &value)) {
        total = value;
      } else if (re2::RE2::PartialMatch(line, kRecovery, &word)) {
        recovery = word;
      } else if (re2::RE2::PartialMatch(line, kBlock, &word)) {
        stats[fmt::format("{}/{}", word, recovery)] += total;
        total = 0;
      }
    }
    EXPECT_FALSE(stats.empty()) << "SER_STATS unavailable";
    XLOG(INFO) << "SER_STATS: " << stats.size() << " blocks read";
    return stats;
  }

  static void flattenStats(
      const folly::dynamic& node,
      const std::string& path,
      std::map<std::string, int64_t>& leaves) {
    if (node.isObject()) {
      for (const auto& [key, value] : node.items()) {
        flattenStats(
            value,
            path.empty() ? key.asString() : path + "." + key.asString(),
            leaves);
      }
    } else if (node.isArray()) {
      for (size_t i = 0; i < node.size(); ++i) {
        flattenStats(node[i], fmt::format("{}[{}]", path, i), leaves);
      }
    } else if (node.isInt()) {
      leaves[path] = node.asInt();
    }
  }

  static std::map<std::string, int64_t> statLeaves(
      const multiswitch::HwSwitchStats& stats) {
    std::map<std::string, int64_t> leaves;
    flattenStats(
        facebook::thrift::to_dynamic(
            stats, facebook::thrift::dynamic_format::PORTABLE),
        "",
        leaves);
    return leaves;
  }

  // Every integer FBOSS publishes for the switch: ASIC errors (parity, DNX
  // per-block interrupts), integrity drops, port/RIF/PHY error counters.
  // An error-class counter that moves fails; any other drop or discard
  // that moves is logged.
  void verifySwitchStatsClean(
      const multiswitch::HwSwitchStats& before,
      const multiswitch::HwSwitchStats& after,
      uint64_t allowedMasks) {
    static const re2::RE2 kSkip(
        R"((?i)(^|\.)(timestamp|timeCollected|hwResourceStats|switchWatermarkStats|switchTemperatureStats|bufferPoolStats_DEPRECATED|flowletStats|teFlowStats|aclStats)(\.|$))");
    static const re2::RE2 kBenign(
        R"((?i)fecCorrect|allocation_errors|fabric_reachability|missingCount)");
    // Link health: bit errors on a wire are dropped by the MAC's FCS check
    // and belong to link tests, not to the switch corrupting packets.
    static const re2::RE2 kLink(
        R"((?i)\.(inErrors_|outErrors_|fecUncorrectableErrors|fecCodewords_|llrRxAckNackSeqError_|llrTxError_))");
    static const re2::RE2 kIntegrity(
        R"((?i)error|errs|parity|integrity|corrupt|uncorrect|crc|interrupt_?masked|rqp)");
    static const re2::RE2 kDrop(R"((?i)drop|discard)");
    static const re2::RE2 kMasked(R"((?i)interrupt_?masked)");
    // With no wire, as in internal loopback, a link error is the chip's own.
    // The FEC codeword histogram counts clean codewords too, so it never is.
    static const re2::RE2 kPortStat(R"(^hwPortStats\.([^.]+)\.)");
    static const re2::RE2 kHistogram(R"(\.fecCodewords_)");
    std::set<std::string> loopbackPorts;
    for (const auto& portId : trafficPorts()) {
      auto port = getProgrammedState()->getPorts()->getNodeIf(portId);
      if (port && port->getLoopbackMode() != cfg::PortLoopbackMode::NONE) {
        loopbackPorts.insert(port->getName());
      }
    }
    auto leavesBefore = statLeaves(before);
    size_t checked = 0;
    for (const auto& [path, valueAfter] : statLeaves(after)) {
      auto it = leavesBefore.find(path);
      if (it == leavesBefore.end() || re2::RE2::PartialMatch(path, kSkip)) {
        continue;
      }
      if (re2::RE2::PartialMatch(path, kLink)) {
        std::string portName;
        if (!re2::RE2::PartialMatch(path, kPortStat, &portName) ||
            !loopbackPorts.count(portName) ||
            re2::RE2::PartialMatch(path, kHistogram)) {
          continue;
        }
      }
      auto delta = valueAfter - it->second;
      bool integrity = re2::RE2::PartialMatch(path, kIntegrity) &&
          !re2::RE2::PartialMatch(path, kBenign);
      checked += integrity ? 1 : 0;
      if (delta == 0) {
        continue;
      }
      if (integrity && delta <= allowedMasks &&
          re2::RE2::PartialMatch(path, kMasked)) {
        XLOG(INFO) << fmt::format(
            "{} went {} -> {} (interrupts masked by the SDK)",
            path,
            it->second,
            valueAfter);
      } else if (integrity) {
        ADD_FAILURE() << fmt::format(
            "{} went {} -> {}", path, it->second, valueAfter);
      } else if (
          re2::RE2::PartialMatch(path, kDrop) ||
          re2::RE2::PartialMatch(path, kBenign)) {
        XLOG(INFO) << fmt::format(
            "stat {} moved by {} ({} -> {})",
            path,
            delta,
            it->second,
            valueAfter);
      }
    }
    XLOG(INFO) << "switch stats: " << checked << " error counters checked";
  }

  // XGS positive control, the counterpart of the DNX one in
  // verifySramCrcCheckerFires: plant one single-bit ECC error in a memory and
  // require SER_STATS to count it, proving the SER path the clean run relied
  // on can report. The SDK corrects it from its table cache.
  void verifySerDetectionWorks() {
    std::vector<std::string> pts;
    folly::split(',', FLAGS_packet_integrity_ser_inject_pts, pts, true);
    if (pts.empty()) {
      return;
    }
    auto before = serStats();
    if (before.empty()) {
      return;
    }
    // Skip memories the chip does not SER-protect; the first protected one is
    // the control, so any failure on it fails the test.
    std::string injectedPt;
    for (const auto& pt : pts) {
      auto control =
          sdkShell("bsh", fmt::format("lt SER_PT_CONTROL lookup PT_ID={}", pt));
      static const re2::RE2 kCheck(R"(ECC_PARITY_CHECK=(?:0x)?([01])\b)");
      std::string check;
      if (!re2::RE2::PartialMatch(control, kCheck, &check)) {
        XLOG(INFO) << pt << " is not SER-protected on this chip, skipping:\n"
                   << control;
        continue;
      }
      if (check != "1") {
        ADD_FAILURE() << "ECC/parity checking is disabled on " << pt
                      << ", so the SER path the clean run relies on is off:\n"
                      << control;
        return;
      }
      auto inject = sdkShell(
          "bsh",
          fmt::format(
              "lt SER_INJECTION update PT_ID={} PT_INDEX=0 PT_INSTANCE=0 "
              "PT_COPY=0 XOR_BANK=0 INJECT_ERR_BIT_NUM=SER_SINGLE_BIT_ERR "
              "INJECT_VALIDATE=SER_VALIDATION TIME_TO_WAIT=1000",
              pt));
      auto status = sdkShell("bsh", "lt SER_INJECTION_STATUS traverse -l");
      XLOG(INFO) << "SER injection into " << pt << ":\n"
                 << inject << "\n"
                 << status;
      static const re2::RE2 kInjected(R"(SER_ERR_INJECTED=(0x0*)?1\b)");
      if (!re2::RE2::PartialMatch(status, kInjected)) {
        ADD_FAILURE() << "SER injection into " << pt
                      << " failed although its checking is enabled:\n"
                      << inject << "\n"
                      << status;
        return;
      }
      injectedPt = pt;
      break;
    }
    if (injectedPt.empty()) {
      ADD_FAILURE() << "none of --packet_integrity_ser_inject_pts ("
                    << FLAGS_packet_integrity_ser_inject_pts
                    << ") is SER-protected on this chip, so the SER path the "
                       "clean run relies on is unproven";
      return;
    }
    std::this_thread::sleep_for(std::chrono::seconds(2));
    auto after = serStats();
    uint64_t total = 0;
    for (const auto& [block, count] : after) {
      auto it = before.find(block);
      total += count - (it == before.end() ? 0 : it->second);
    }
    XLOG(INFO) << "SER events counted after injecting into " << injectedPt
               << ": " << total;
    EXPECT_GT(total, 0) << "SER_STATS did not count an injected ECC error in "
                        << injectedPt;
  }

  void verifySerStatsClean(
      const std::map<std::string, uint64_t>& before,
      const std::map<std::string, uint64_t>& after,
      const std::string& when) {
    if (before.empty()) {
      return;
    }
    EXPECT_FALSE(after.empty()) << "SER_STATS unreadable " << when;
    for (const auto& [block, count] : after) {
      auto it = before.find(block);
      auto prior = it == before.end() ? 0 : it->second;
      EXPECT_EQ(count, prior) << "SER events in " << block << " " << when;
    }
  }

  // Link-quality results of the health check (the MAC's FEC error monitor,
  // PCS, link faults, serdes) say nothing about bits changing inside the
  // switch, so they only warn. Memory errors never count as one, whatever
  // block reports them.
  static bool isLinkSignal(const std::string& name) {
    static const re2::RE2 kLink(
        R"((?i).*(fdr_interrupt|fec|pcs|link|lss|fault|pmd|serdes|rxlos).*)");
    static const re2::RE2 kMemory(R"((?i).*(ecc|par|crc|[12]b|mbe|sbe).*)");
    return re2::RE2::FullMatch(name, kLink) &&
        !re2::RE2::FullMatch(name, kMemory);
  }

  // The SDK's post-traffic health check (hchk). It expects traffic stopped,
  // so it runs once every packet of a pattern is collected.
  void verifyXgsHealth(const std::string& when) {
    if (!FLAGS_packet_integrity_check_xgs_health || !isBroadcomXgs()) {
      return;
    }
    constexpr std::string_view kPass = "Health Check PASS";
    constexpr std::string_view kFail = "Health Check FAIL";
    std::string out;
    for (int attempt = 0; attempt < 3; ++attempt) {
      out = sdkShell("dsh", "hchk");
      if (out.find(kPass) != std::string::npos ||
          out.find(kFail) != std::string::npos) {
        break;
      }
    }
    if (out.find(kFail) != std::string::npos) {
      std::vector<std::string> link;
      std::vector<std::string> other;
      std::istringstream lines(out);
      std::string line;
      while (std::getline(lines, line)) {
        if (line.find("FAIL:") != std::string::npos) {
          (isLinkSignal(line) ? link : other).push_back(line);
        }
      }
      if (other.empty() && !link.empty()) {
        XLOG(WARN) << "SDK health check flagged link signals only " << when
                   << ", not packet corruption:\n"
                   << folly::join("\n", link);
      } else {
        ADD_FAILURE() << "SDK health check failed " << when << ":\n"
                      << out.substr(0, 4000);
      }
    } else if (out.find(kPass) == std::string::npos) {
      ADD_FAILURE() << "SDK health check (dsh hchk) gave no verdict " << when
                    << "; on a chip without one set "
                       "--packet_integrity_check_xgs_health=false:\n"
                    << out.substr(0, 2000);
    } else {
      XLOG(INFO) << "SDK health check passed " << when;
    }
  }

  void runByteCompare(LoopMode mode) {
    mode_ = mode;
    drainDiagShellBanner();
    if (isBroadcomDnx()) {
      enableDatapathChecks();
    }
    auto switchId = getCurrentSwitchIdForTesting();
    auto switchIndex =
        getSw()->getSwitchInfoTable().getSwitchIndexFromSwitchId(switchId);
    ASSERT_GE(FLAGS_packet_integrity_pkts_per_port, 1)
        << "--packet_integrity_pkts_per_port must be at least 1";
    removeTraps();
    setupTraffic();
    auto asicBefore = freshHwSwitchStats(switchIndex);
    uint32_t nextSeq = 0;
    for (const auto& pattern : dataPatterns()) {
      auto result = runPattern(pattern, nextSeq);
      EXPECT_EQ(result.corrupted, 0) << "pattern " << pattern.name;
      EXPECT_EQ(result.unknown, 0) << "pattern " << pattern.name;
      if (hopLimitPreserved()) {
        EXPECT_EQ(result.hopLimitChanged, 0) << "pattern " << pattern.name;
      }
      EXPECT_EQ(result.received, result.injected)
          << "pattern " << pattern.name
          << " lost packets (a corrupted packet can be dropped by a CRC "
             "checker instead of delivered)";
    }

    auto asicAfter = freshHwSwitchStats(switchIndex);
    // The SDK masks an interrupt that keeps firing, which FBOSS counts; each
    // interrupt that fired may be masked once.
    verifySwitchStatsClean(asicBefore, asicAfter, firedInterrupts_.size());
    XLOG(INFO) << "interrupts that fired: " << firedInterrupts_.size()
               << ", unknown: " << unknownInterrupts_;
    for (const auto& line : firedInterrupts_) {
      XLOG(INFO) << "  interrupt " << line;
    }
    if (isBroadcomDnx()) {
      verifySramCrcCheckerFires(nextSeq);
    } else if (FLAGS_packet_integrity_check_ser_stats && isBroadcomXgs()) {
      verifySerDetectionWorks();
    }
  }

  // Switch stats collected after this call: FBOSS caches the last snapshot,
  // which can predate the soak.
  multiswitch::HwSwitchStats freshHwSwitchStats(uint16_t switchIndex) {
    auto stale = getHwSwitchStats(switchIndex);
    multiswitch::HwSwitchStats stats;
    checkWithRetry(
        [&]() {
          stats = getHwSwitchStats(switchIndex);
          return *stats.timestamp() != *stale.timestamp();
        },
        30,
        std::chrono::milliseconds(1000),
        " fetch fresh switch stats");
    return stats;
  }

  LoopMode mode_{LoopMode::ROUTED};
  // The L2 ring runs through the ports in descending order.
  bool reverseRing_{false};
  std::optional<uint64_t> seed_;
  std::optional<int> ireCount_;
  // Data-path checker registers this chip has, found on the first read.
  std::optional<std::vector<std::string>> checkerRegisters_;
  // Corrupted packets of the current pattern still to be hex dumped.
  int hexDumpsLeft_{0};
  bool bannerDrained_{false};
  // SDK interrupts that fired, with the pattern they fired during.
  std::vector<std::string> firedInterrupts_;
  int unknownInterrupts_{0};
};

TEST_F(AgentPacketIntegrityTest, routedSnakeByteCompare) {
  if (!isBroadcom()) {
    GTEST_SKIP() << "Packet integrity checks need a Broadcom ASIC";
  }
  auto setup = []() {};
  auto verify = [this]() { runByteCompare(LoopMode::ROUTED); };
  verifyAcrossWarmBoots(setup, verify);
}

// The L2 ring needs VLAN bridging, which VOQ switches do not do.
class AgentPacketIntegrityL2Test : public AgentPacketIntegrityTest {
 protected:
  std::vector<ProductionFeature> getProductionFeaturesVerified()
      const override {
    return {ProductionFeature::VLAN, ProductionFeature::CPU_RX_TX};
  }
};

TEST_F(AgentPacketIntegrityL2Test, l2SnakeByteCompare) {
  if (!isBroadcom()) {
    GTEST_SKIP() << "Packet integrity checks need a Broadcom ASIC";
  }
  auto setup = []() {};
  auto verify = [this]() { runByteCompare(LoopMode::L2_SNAKE); };
  verifyAcrossWarmBoots(setup, verify);
}

// The same ring run through the ports the other way, so every hop between
// pipes is also crossed in the opposite direction.
TEST_F(AgentPacketIntegrityL2Test, l2SnakeReverseByteCompare) {
  if (!isBroadcom()) {
    GTEST_SKIP() << "Packet integrity checks need a Broadcom ASIC";
  }
  auto setup = []() {};
  auto verify = [this]() {
    reverseRing_ = true;
    runByteCompare(LoopMode::L2_SNAKE);
  };
  verifyAcrossWarmBoots(setup, verify);
}

} // namespace facebook::fboss
