/*
 *  Copyright (c) 2004-present, Facebook, Inc.
 *  All rights reserved.
 *
 *  This source code is licensed under the BSD-style license found in the
 *  LICENSE file in the root directory of this source tree. An additional grant
 *  of patent rights can be found in the PATENTS file in the same directory.
 *
 */
<<<<<<< HEAD
=======
#include "fboss/agent/FbossError.h"
#include "fboss/agent/HwSwitchCallback.h"
#include "fboss/agent/RxPacket.h"
#include "fboss/agent/hw/sai/switch/ConcurrentIndices.h"
>>>>>>> 6a5d4c43f5 (NOS-25745: Handle SAI FDB move events in software MAC learning (#3507))
#include "fboss/agent/hw/sai/switch/SaiBridgeManager.h"
#include "fboss/agent/hw/sai/switch/SaiFdbManager.h"
#include "fboss/agent/hw/sai/switch/SaiPortManager.h"
#include "fboss/agent/hw/sai/switch/SaiSwitchManager.h"
#include "fboss/agent/hw/sai/switch/SaiVlanManager.h"
#include "fboss/agent/hw/sai/switch/tests/ManagerTestBase.h"
#include "fboss/agent/state/MacEntry.h"
#include "fboss/agent/state/MacTable.h"
#include "fboss/agent/state/StateUtils.h"
#include "fboss/agent/state/SwitchSettings.h"
#include "fboss/agent/state/SwitchState.h"
#include "fboss/agent/state/Vlan.h"
#include "fboss/agent/types.h"

#include <folly/synchronization/Baton.h>
#include <gflags/gflags.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>

<<<<<<< HEAD
=======
#include <algorithm>
#include <chrono>
#include <optional>
#include <utility>

>>>>>>> 6a5d4c43f5 (NOS-25745: Handle SAI FDB move events in software MAC learning (#3507))
using namespace facebook::fboss;

DECLARE_uint32(fake_sai_fdb_table_size);

class FdbManagerTest : public ManagerTestBase {
 public:
  void SetUp() override {
    setupStage = SetupStage::PORT | SetupStage::VLAN | SetupStage::INTERFACE;
    ManagerTestBase::SetUp();
    intf0 = testInterfaces[1];
  }

  void checkFdbEntry(sai_uint32_t metadata = 0) {
    auto vlanHandle =
        saiManagerTable->vlanManager().getVlanHandle(VlanID(intf0.id));
    auto vlanId = vlanHandle->vlan->adapterKey();
    SaiFdbTraits::FdbEntry entry{1, vlanId, kMac()};
    auto portHandle = saiManagerTable->portManager().getPortHandle(
        PortID(intf0.remoteHosts[0].port.id));
    auto expectedBridgePortId = portHandle->bridgePort->adapterKey();
    auto bridgePortId = saiApiTable->fdbApi().getAttribute(
        entry, SaiFdbTraits::Attributes::BridgePortId{});
    EXPECT_EQ(bridgePortId, expectedBridgePortId);
    EXPECT_EQ(
        saiApiTable->fdbApi().getAttribute(
            entry, SaiFdbTraits::Attributes::Metadata{}),
        metadata);
  }

  void addMacEntry(std::optional<sai_uint32_t> classId = std::nullopt) {
    updateOraAddMacEntry(kMac(), classId, false);
  }

  void updateMacEntry(std::optional<sai_uint32_t> classId = std::nullopt) {
    updateOraAddMacEntry(kMac(), classId, true);
  }

  void removeMacEntry() {
    auto newState = programmedState->clone();
    auto newMacTable = newState->getVlans()
                           ->getNode(VlanID(intf0.id))
                           ->getMacTable()
                           ->modify(VlanID(intf0.id), &newState);
    newMacTable->removeEntry(kMac());
    applyNewState(newState);
  }

  void createHwOnlyFdbEntry(
      folly::MacAddress mac,
      PortID port,
      sai_fdb_entry_type_t type) {
    sai_object_id_t bridgePortId = saiManagerTable->portManager()
                                       .getPortHandle(port)
                                       ->bridgePort->adapterKey();
    sai_object_id_t switchId =
        saiManagerTable->switchManager().getSwitchSaiId();
    saiApiTable->fdbApi().create<SaiFdbTraits>(
        SaiFdbTraits::FdbEntry{switchId, 0, mac},
        SaiFdbTraits::CreateAttributes{type, bridgePortId, std::nullopt});
  }

  bool isInHw(folly::MacAddress mac) const {
    for (const auto& [key, _] : FakeSai::getInstance()->fdbManager.map()) {
      if (std::get<folly::MacAddress>(key) == mac) {
        return true;
      }
    }
    return false;
  }

  TestInterface intf0;

  static folly::MacAddress kMac() {
    return folly::MacAddress{"00:11:11:11:11:11"};
  }

 private:
  std::shared_ptr<MacEntry> makeMacEntry(
      folly::MacAddress mac,
      std::optional<sai_uint32_t> classId) {
    std::optional<cfg::AclLookupClass> metadata;
    if (classId) {
      metadata = static_cast<cfg::AclLookupClass>(classId.value());
    }
    return std::make_shared<MacEntry>(
        mac,
        PortDescriptor(PortID(intf0.remoteHosts[0].port.id)),
        std::optional<cfg::AclLookupClass>(metadata));
  }
  void updateOraAddMacEntry(
      folly::MacAddress mac,
      std::optional<sai_uint32_t> classId,
      bool update) {
    auto macEntry = makeMacEntry(mac, classId);
    auto newState = programmedState->clone();
    auto newMacTable = newState->getVlans()
                           ->getNode(VlanID(intf0.id))
                           ->getMacTable()
                           ->modify(VlanID(intf0.id), &newState);
    if (update) {
      newMacTable->updateEntry(
          macEntry->getMac(), macEntry->getPort(), macEntry->getClassID());
    } else {
      newMacTable->addEntry(macEntry);
    }
    applyNewState(newState);
  }
};

TEST_F(FdbManagerTest, addFdbEntry) {
  addMacEntry();
  checkFdbEntry();
}

TEST_F(FdbManagerTest, addFdbEntryWithMetdata) {
  addMacEntry(42);
  checkFdbEntry(42);
}

TEST_F(FdbManagerTest, addRemoveMetadata) {
  addMacEntry();
  checkFdbEntry();
  updateMacEntry(42);
  checkFdbEntry(42);
  updateMacEntry(std::nullopt);
  checkFdbEntry();
}

TEST_F(FdbManagerTest, doubleAddFdbEntry) {
  addMacEntry();
  EXPECT_THROW(addMacEntry(), FbossError);
}

TEST_F(FdbManagerTest, doubleRemoveFdbEntry) {
  addMacEntry();
  removeMacEntry();
  EXPECT_THROW(removeMacEntry(), FbossError);
}

TEST_F(FdbManagerTest, removeFdbEntryAfterPortVlanChange) {
  addMacEntry();
  auto newState = programmedState->clone();
  newState->getPorts()
      ->getNode(PortID(intf0.remoteHosts[0].port.id))
      ->modify(&newState)
      ->setIngressVlan(VlanID(testInterfaces[2].id));
  applyNewState(newState);

  removeMacEntry();
  EXPECT_TRUE(FakeSai::getInstance()->fdbManager.map().empty());
}

TEST_F(FdbManagerTest, getL2EntriesTest) {
  addMacEntry();
  auto* fdbManager = &saiManagerTable->fdbManager();
  std::vector<L2EntryThrift> l2Entries = fdbManager->getL2Entries();
  ASSERT_FALSE(l2Entries.empty());

  bool found = false;
  for (const auto& entry : l2Entries) {
    if (*entry.mac() == kMac().toString()) {
      found = true;
      break;
    }
  }
  EXPECT_TRUE(found);
}

TEST_F(FdbManagerTest, flushDynamicEntriesOnPort) {
  const folly::MacAddress kDynamic{"02:00:00:00:00:01"};
  const folly::MacAddress kStatic{"02:00:00:00:00:02"};
  const folly::MacAddress kOtherPortDynamic{"02:00:00:00:00:03"};
  auto port = PortID(intf0.remoteHosts[0].port.id);
  auto otherPort = PortID(testInterfaces[2].remoteHosts[0].port.id);
  createHwOnlyFdbEntry(kDynamic, port, SAI_FDB_ENTRY_TYPE_DYNAMIC);
  createHwOnlyFdbEntry(kStatic, port, SAI_FDB_ENTRY_TYPE_STATIC);
  createHwOnlyFdbEntry(
      kOtherPortDynamic, otherPort, SAI_FDB_ENTRY_TYPE_DYNAMIC);

  saiManagerTable->fdbManager().flushDynamicEntries(SaiPortDescriptor(port));

  EXPECT_FALSE(isInHw(kDynamic));
  EXPECT_TRUE(isInHw(kStatic));
  EXPECT_TRUE(isInHw(kOtherPortDynamic));
}

TEST_F(FdbManagerTest, removePortFlushesHwLearnedEntries) {
  const folly::MacAddress kDynamic{"02:00:00:00:00:01"};
  const folly::MacAddress kOtherPortStatic{"02:00:00:00:00:02"};
  const folly::MacAddress kOtherPortDynamic{"02:00:00:00:00:03"};
  auto portId = PortID(intf0.remoteHosts[0].port.id);
  auto otherPortId = PortID(testInterfaces[2].remoteHosts[0].port.id);
  createHwOnlyFdbEntry(kDynamic, portId, SAI_FDB_ENTRY_TYPE_DYNAMIC);
  createHwOnlyFdbEntry(
      kOtherPortStatic, otherPortId, SAI_FDB_ENTRY_TYPE_STATIC);
  createHwOnlyFdbEntry(
      kOtherPortDynamic, otherPortId, SAI_FDB_ENTRY_TYPE_DYNAMIC);

  auto port = programmedState->getPorts()->getNode(portId);
  const auto oldLearningMode = saiApiTable->bridgeApi().getAttribute(
      saiManagerTable->portManager()
          .getPortHandle(portId)
          ->bridgePort->adapterKey(),
      SaiBridgePortTraits::Attributes::FdbLearningMode{});
  saiManagerTable->portManager().removePort(port);

  ASSERT_FALSE(isInHw(kDynamic));
  EXPECT_TRUE(isInHw(kOtherPortStatic));
  EXPECT_TRUE(isInHw(kOtherPortDynamic));

  saiManagerTable->portManager().addPort(port);
  saiManagerTable->portManager().addBridgePort(port);
  const auto bridgePortId = saiManagerTable->portManager()
                                .getPortHandle(portId)
                                ->bridgePort->adapterKey();
  EXPECT_EQ(
      saiApiTable->bridgeApi().getAttribute(
          bridgePortId, SaiBridgePortTraits::Attributes::FdbLearningMode{}),
      oldLearningMode);
  createHwOnlyFdbEntry(kDynamic, portId, SAI_FDB_ENTRY_TYPE_STATIC);
  auto switchId = saiManagerTable->switchManager().getSwitchSaiId();
  SaiFdbTraits::FdbEntry entry{switchId, 0, kDynamic};
  EXPECT_EQ(
      saiApiTable->fdbApi().getAttribute(
          entry, SaiFdbTraits::Attributes::BridgePortId{}),
      bridgePortId);
  EXPECT_EQ(
      saiApiTable->fdbApi().getAttribute(
          entry, SaiFdbTraits::Attributes::Type{}),
      SAI_FDB_ENTRY_TYPE_STATIC);
}

TEST_F(FdbManagerTest, macLimitErrorDisableFlushesDynamicEntries) {
  const folly::MacAddress kDynamic{"02:00:00:00:00:01"};
  const folly::MacAddress kStatic{"02:00:00:00:00:02"};
  auto portId = PortID(intf0.remoteHosts[0].port.id);
  createHwOnlyFdbEntry(kDynamic, portId, SAI_FDB_ENTRY_TYPE_DYNAMIC);
  createHwOnlyFdbEntry(kStatic, portId, SAI_FDB_ENTRY_TYPE_STATIC);

  auto newState = programmedState->clone();
  auto port = newState->getPorts()->getNodeIf(portId)->modify(&newState);
  port->setAdminState(cfg::PortState::DISABLED);
  port->addError(PortError::ERROR_DISABLE_MAC_LIMIT_EXCEEDED);
  applyNewState(newState);

  EXPECT_FALSE(isInHw(kDynamic));
  EXPECT_TRUE(isInHw(kStatic));
}

TEST_F(FdbManagerTest, macLimitErrorDisableRemovesManagedDynamicEntries) {
  addMacEntry();
  ASSERT_TRUE(isInHw(kMac()));

  // The error-disable update removes the port's MACs and disables the port
  auto portId = PortID(intf0.remoteHosts[0].port.id);
  auto newState = programmedState->clone();
  newState->getVlans()
      ->getNode(VlanID(intf0.id))
      ->getMacTable()
      ->modify(VlanID(intf0.id), &newState)
      ->removeEntry(kMac());
  auto port = newState->getPorts()->getNodeIf(portId)->modify(&newState);
  port->setAdminState(cfg::PortState::DISABLED);
  port->addError(PortError::ERROR_DISABLE_MAC_LIMIT_EXCEEDED);
  applyNewState(newState);

  EXPECT_FALSE(isInHw(kMac()));
}

class FdbManagerStaticFdbEvictTest : public FdbManagerTest {
 protected:
  void SetUp() override {
    FdbManagerTest::SetUp();
    auto newState = programmedState->clone();
    utility::getFirstNodeIf(newState->getSwitchSettings())
        ->modify(&newState)
        ->setStaticFdbEvictDynamic(true);
    applyNewState(newState);
  }

  void addMac(folly::MacAddress mac, MacEntryType type) {
    auto newState = programmedState->clone();
    newState->getVlans()
        ->getNode(VlanID(intf0.id))
        ->getMacTable()
        ->modify(VlanID(intf0.id), &newState)
        ->addEntry(
            std::make_shared<MacEntry>(
                mac,
                PortDescriptor(PortID(intf0.remoteHosts[0].port.id)),
                std::optional<cfg::AclLookupClass>(std::nullopt),
                type));
    applyNewState(newState);
  }

  gflags::FlagSaver flagSaver_;
};

// With eviction enabled from switch settings, a static entry programmed through
// SaiFdbManager into a table full of dynamic entries makes HW evict one.
TEST_F(FdbManagerStaticFdbEvictTest, staticEntryEvictsDynamicOnFullTable) {
  const folly::MacAddress kDynamic1{"02:00:00:00:00:01"};
  const folly::MacAddress kDynamic2{"02:00:00:00:00:02"};
  const folly::MacAddress kStatic{"02:00:00:00:00:10"};
  FLAGS_fake_sai_fdb_table_size =
      static_cast<uint32_t>(FakeSai::getInstance()->fdbManager.map().size()) +
      2;
  addMac(kDynamic1, MacEntryType::DYNAMIC_ENTRY);
  addMac(kDynamic2, MacEntryType::DYNAMIC_ENTRY);

  addMac(kStatic, MacEntryType::STATIC_ENTRY);

  EXPECT_TRUE(isInHw(kStatic));
  EXPECT_NE(isInHw(kDynamic1), isInHw(kDynamic2));
}

namespace {
class MockHwSwitchCallback : public HwSwitchCallback {
 public:
  MOCK_METHOD(
      void,
      packetReceived,
      (std::unique_ptr<RxPacket>),
      (noexcept, override));
  MOCK_METHOD(
      void,
      linkStateChanged,
      (PortID,
       bool,
       cfg::PortType,
       std::optional<phy::LinkFaultStatus>,
       std::optional<AggregatePortID>),
      (override));
  MOCK_METHOD(
      void,
      linkActiveStateChangedOrFwIsolated,
      ((const std::map<PortID, bool>&), bool, const std::optional<uint32_t>&),
      (override));
  MOCK_METHOD(
      void,
      linkAdminStateChangedByFw,
      (const std::vector<int32_t>&),
      (override));
  MOCK_METHOD(
      void,
      linkConnectivityChanged,
      ((const std::map<PortID, multiswitch::FabricConnectivityDelta>&)),
      (override));
  MOCK_METHOD(
      void,
      switchReachabilityChanged,
      (const SwitchID, (const std::map<SwitchID, std::set<PortID>>&)),
      (override));
  MOCK_METHOD(
      void,
      l2LearningUpdateReceived,
      (L2Entry, L2EntryUpdateType),
      (override));
  MOCK_METHOD(void, exitFatal, (), (const, noexcept, override));
  MOCK_METHOD(
      void,
      pfcWatchdogStateChanged,
      (const PortID&, const bool),
      (override));
  MOCK_METHOD(
      void,
      registerStateObserver,
      (StateObserver*, const std::string&),
      (override));
  MOCK_METHOD(void, unregisterStateObserver, (StateObserver*), (override));
};
} // namespace

class FdbEventTest : public FdbManagerTest {
 public:
  void SetUp() override {
    hwSwitchCallback = &callback;
    FdbManagerTest::SetUp();
    saiManagerTable->bridgeManager().setL2LearningMode(
        cfg::L2LearningMode::SOFTWARE);
    saiSwitch()->switchRunStateChanged(SwitchRunState::CONFIGURED);
  }

  SaiSwitch* saiSwitch() const {
    return static_cast<SaiSwitch*>(saiPlatform->getHwSwitch());
  }

  // Sends one FDB event for kMac() on the port and returns the L2 update that
  // SaiSwitch reports for it.
  std::optional<std::pair<L2Entry, L2EntryUpdateType>> sendFdbEvent(
      sai_fdb_event_t event,
      PortID port) {
    std::optional<std::pair<L2Entry, L2EntryUpdateType>> update;
    folly::Baton<> received;
    EXPECT_CALL(callback, l2LearningUpdateReceived(testing::_, testing::_))
        .WillOnce([&](L2Entry entry, L2EntryUpdateType type) {
          update.emplace(std::move(entry), type);
          received.post();
        });

    sai_attribute_t attr{};
    attr.id = SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID;
    attr.value.oid = saiManagerTable->portManager()
                         .getPortHandle(port)
                         ->bridgePort->adapterKey();
    sai_fdb_event_notification_data_t data{};
    data.event_type = event;
    toSaiMacAddress(kMac(), data.fdb_entry.mac_address);
    data.attr_count = 1;
    data.attr = &attr;
    saiSwitch()->fdbEventCallback(1, &data);

    EXPECT_TRUE(received.try_wait_for(std::chrono::seconds(10)));
    testing::Mock::VerifyAndClearExpectations(&callback);
    return update;
  }

  testing::NiceMock<MockHwSwitchCallback> callback;
};

// A move is reported as an add on the new port, same as a learn.
TEST_F(FdbEventTest, learnThenMove) {
  const auto learnType =
      saiPlatform->getAsic()->isSupported(HwAsic::Feature::PENDING_L2_ENTRY)
      ? L2Entry::L2EntryType::L2_ENTRY_TYPE_PENDING
      : L2Entry::L2EntryType::L2_ENTRY_TYPE_VALIDATED;
  const std::vector<std::pair<sai_fdb_event_t, const TestInterface*>> kEvents{
      {SAI_FDB_EVENT_LEARNED, &testInterfaces[1]},
      {SAI_FDB_EVENT_MOVE, &testInterfaces[2]}};
  for (const auto& [event, intf] : kEvents) {
    const PortID port(intf->remoteHosts[0].port.id);
    auto update = sendFdbEvent(event, port);
    ASSERT_TRUE(update.has_value());
    EXPECT_EQ(update->second, L2EntryUpdateType::L2_ENTRY_UPDATE_TYPE_ADD);
    EXPECT_EQ(update->first.getMac(), kMac());
    EXPECT_EQ(update->first.getPort(), PortDescriptor(port));
    EXPECT_EQ(update->first.getVlanID(), VlanID(intf->id));
    EXPECT_EQ(update->first.getType(), learnType);
  }
}
