#pragma once

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <esp_timer.h>

#include "BBSCore.h"
#include "BBSEventPush.h"
#if BBS_COMPILE_TRAINER
#include "BBSTrainerNimBLE.h"
#endif

// Device side of BlePort (§2): raw-GAP scan with a static callback, one
// reused client per slot with static callbacks, the reset detector, the
// GATT esp_timer and the local relay server. NimBLE callbacks only push
// events (§2 callback rule). Included only by BikeSensor.cpp.

static_assert(BLE_HS_EALREADY == BikeSensor::internal::kHsEAlready, "");
static_assert(BLE_HS_EBUSY == BikeSensor::internal::kHsEBusy, "");
static_assert(BLE_HS_ENOTSYNCED == BikeSensor::internal::kHsENotSynced, "");
static_assert(BLE_HS_ENOMEM == BikeSensor::internal::kHsENoMem, "");
static_assert(BLE_HS_HCI_ERR(BLE_ERR_MEM_CAPACITY) == BikeSensor::internal::kHciMemCapacity, "");
static_assert(BLE_HS_HCI_ERR(BLE_ERR_CONN_LIMIT) == BikeSensor::internal::kHciConnLimit, "");
static_assert(BLE_HS_CONN_HANDLE_NONE == BikeSensor::internal::kConnHandleNone, "");

namespace BikeSensor {
namespace internal {

class NimBLEPort final : public BlePort {
 public:
  static constexpr uint8_t kSlots = kSlotCount;

  // Before the first Core call. One instance per program; gapScanCb finds it
  // through self_.
  void attach(Core& core) {
    core_ = &core;
    self_ = this;
#if BBS_COMPILE_TRAINER
    trainer_.attach(core.trainer().queue());
    core.trainer().attach(trainer_);
#endif
  }

  bool stackReady() override { return NimBLEDevice::isInitialized(); }
  bool stackInit(const char* gapName) override { return NimBLEDevice::init(gapName); }

  // After NimBLEDevice::init(). False if a client, the reset detector or the
  // GATT timer cannot be created; a retry keeps what exists.
  bool open() override {
    for (uint8_t i = 0; i < kSlots; ++i) {
      if (clients_[i] == nullptr) clients_[i] = NimBLEDevice::createClient();
      if (clients_[i] == nullptr) return false;
      clientCb_[i].slot = i;
      clients_[i]->setClientCallbacks(&clientCb_[i], false);
    }
    NimBLEScan* scan = NimBLEDevice::getScan();
    if (scan == nullptr) return false;
    scan->setScanCallbacks(&resetDetector_, false);
    if (gattTimer_ != nullptr) return true;
    esp_timer_create_args_t args{};
    args.callback = gattTimerCb;
    args.arg = this;
    args.dispatch_method = ESP_TIMER_TASK;
    args.name = "bbs_gatt";
    return esp_timer_create(&args, &gattTimer_) == ESP_OK;
  }

  // deinit(true) deletes the server, advertising, scan and clients; forget
  // them. A client with a handle would survive it: ble_hs_stop does not wait
  // for a terminating link, then deleteClient's disconnect() fails
  // (NimBLEDevice.cpp:365–369).
  bool close() override {
    for (NimBLEClient* client : clients_) {
      if (client != nullptr && client->getConnHandle() != BLE_HS_CONN_HANDLE_NONE) return false;
    }
    if (gattTimer_ != nullptr) {
      if (esp_timer_delete(gattTimer_) != ESP_OK) return false;
      gattTimer_ = nullptr;
    }
    if (!NimBLEDevice::deinit(true)) return false;
    for (uint8_t i = 0; i < kSlots; ++i) {
      clients_[i] = nullptr;
      localChr_[i] = nullptr;
      featureChr_[i] = nullptr;
    }
    locationChr_ = nullptr;
    server_ = nullptr;
#if BBS_COMPILE_TRAINER
    trainer_.forget();
#endif
    return true;
  }

  uint32_t nowMs() override { return millis(); }
  void waitTick() override { vTaskDelay(1); }

  bool hsSynced() override { return ble_hs_synced() != 0; }
  bool discActive() override { return ble_gap_disc_active() != 0; }
  bool connActive() override { return ble_gap_conn_active() != 0; }

  int discStart(uint16_t epoch, uint32_t durationMs, bool filterDuplicates) override {
    // NimBLE's rule (NimBLEDevice::onSync), not ble_hs_id_infer_auto(): that prefers a
    // random address the controller lacks after end() + begin() (§5.3).
    const uint8_t ownAddrType = ble_hs_id_copy_addr(BLE_ADDR_PUBLIC, nullptr, nullptr) == 0
                                    ? BLE_OWN_ADDR_PUBLIC
                                    : BLE_OWN_ADDR_RANDOM;
    ble_gap_disc_params params{};
    params.itvl = 97;                   // 2.x server/sleep-scan parameters
    params.window = 67;
    params.passive = 0;
    params.filter_duplicates = filterDuplicates ? 1 : 0;
    return ble_gap_disc(ownAddrType, static_cast<int32_t>(durationMs), &params, gapScanCb,
                        reinterpret_cast<void*>(static_cast<uintptr_t>(epoch)));
  }

  int discCancel() override { return ble_gap_disc_cancel(); }

  // Before the first open(), and after close(), there are no clients:
  // nothing connects and nothing is connected.
  bool connect(uint8_t slot, const uint8_t mac[6], uint8_t addrType) override {
    NimBLEClient* client = clients_[slot];
    if (client == nullptr) return false;
    client->setConnectTimeout(BBS_CONNECT_TIMEOUT_MS);
    client->setConnectRetries(0);
    return client->connect(NimBLEAddress(mac, addrType), true, true);
  }

  int lastError(uint8_t slot) override {
    return clients_[slot] != nullptr ? clients_[slot]->getLastError() : BLE_HS_ENOTSYNCED;
  }
  bool cancelConnect(uint8_t slot) override {
    return clients_[slot] != nullptr && clients_[slot]->cancelConnect();
  }
  bool disconnect(uint8_t slot) override {
    return clients_[slot] != nullptr && clients_[slot]->disconnect();
  }
  bool isConnected(uint8_t slot) override {
    return clients_[slot] != nullptr && clients_[slot]->isConnected();
  }
  uint16_t connHandle(uint8_t slot) override {
    return clients_[slot] != nullptr ? clients_[slot]->getConnHandle() : BLE_HS_CONN_HANDLE_NONE;
  }

  bool gattPass(uint8_t slot, SensorType type, GattResult& out) override {
    NimBLEClient* client = clients_[slot];
    out = GattResult{};
    NimBLERemoteService* service = client->getService(NimBLEUUID(serviceUuid(type)));
    if (service == nullptr) return false;
    NimBLERemoteCharacteristic* chr =
        service->getCharacteristic(NimBLEUUID(measurementUuid(type)));
    if (chr == nullptr || !chr->canNotify()) return false;
    uint32_t value = 0;
    if (type != SensorType::HEART_RATE) {          // optional, non-fatal
      out.hasFeature = readLe(service, featureUuid(type), type == SensorType::POWER ? 4 : 2,
                              out.feature);
    }
    if (type == SensorType::POWER && readLe(service, 0x2A5D, 1, value)) {
      out.hasLocation = true;
      out.location = static_cast<uint8_t>(value);
    }
    // §5.2 rev 36: subscribe() returns true without a CCCD, also when the link dropped
    // during descriptor discovery (NimBLERemoteCharacteristic.cpp:246–248).
    if (chr->getDescriptor(NimBLEUUID(static_cast<uint16_t>(0x2902))) == nullptr) return false;
    // Captures one byte: std::function keeps it inline, no heap.
    if (!chr->subscribe(true,
                        [slot](NimBLERemoteCharacteristic*, uint8_t* data, size_t len, bool) {
                          pushNotify(self_->core_->queue(), slot,
                                     self_->core_->attemptGen(slot), data, len);
                        },
                        true)) {
      return false;
    }
    NimBLERemoteService* batt = client->getService(NimBLEUUID(static_cast<uint16_t>(0x180F)));
    if (readLe(batt, 0x2A19, 1, value)) out.battery = static_cast<uint8_t>(value);
    if (!client->isConnected()) return false;   // a link lost after the subscribe (rev 36)
    // Every type (§5.2): NimBLE may pair on demand during the reads or the subscribe.
    out.encrypted = client->getConnInfo().isEncrypted();
    return true;
  }

  void gattTimerStart(uint32_t ms) override {
    esp_timer_start_once(gattTimer_, static_cast<uint64_t>(ms) * 1000u);
  }
  void gattTimerStop() override { esp_timer_stop(gattTimer_); }

  // One local service per type in typeMask (the Core passes begin() mask ∩
  // compiled; rev 31: no runtime service changes), §5.4: measurement
  // (NOTIFY); CSC also Feature 0x2A5C, CP also Feature 0x2A65 and Sensor
  // Location 0x2A5D (READ, defaults until a GATT pass). Each measurement value
  // is pre-sized to BBS_NOTIFY_MAX_LEN, so setValue() in relay() never
  // reallocates (NimBLEAttValue grows only past its capacity).
  bool serverStart(uint8_t typeMask) override {
    if (server_ == nullptr) {
      NimBLEServer* server = NimBLEDevice::createServer();
      if (server == nullptr) return false;
      server->setCallbacks(&serverCb_, false);
      server->advertiseOnDisconnect(false);
      static const uint8_t kZeros[BBS_NOTIFY_MAX_LEN] = {};
      for (SensorType type : kTypes) {
        const int slot = slotIndex(type);
        if (slot < 0 || (typeMask & typeBit(type)) == 0) continue;
        NimBLEService* service = server->createService(NimBLEUUID(serviceUuid(type)));
        NimBLECharacteristic* chr = service->createCharacteristic(
            NimBLEUUID(measurementUuid(type)), NIMBLE_PROPERTY::NOTIFY);
        chr->setValue(kZeros, sizeof(kZeros));
        chrCb_[slot].slot = static_cast<uint8_t>(slot);
        chr->setCallbacks(&chrCb_[slot]);
        if (type != SensorType::HEART_RATE) {
          featureChr_[slot] =
              service->createCharacteristic(NimBLEUUID(featureUuid(type)), NIMBLE_PROPERTY::READ);
        }
        if (type == SensorType::POWER) {
          locationChr_ = service->createCharacteristic(NimBLEUUID(static_cast<uint16_t>(0x2A5D)),
                                                       NIMBLE_PROPERTY::READ);
        }
        setLocalFeature(type, type == SensorType::POWER ? kCpFeatureDefault : kCscFeatureDefault,
                        kCpLocationDefault);
        localChr_[slot] = chr;
      }
#if BBS_COMPILE_TRAINER
      if (core_->trainer().mirror()) trainer_.build(server, core_->trainer().table());
#endif
      server_ = server;
    }
    // The first start must happen while the stack is idle (no advertising,
    // scan, connect or connection); otherwise NimBLE asserts (ble_svc_gap_init).
    // Retry only after an unexpected error, never in a loop: each failed first
    // start re-runs ble_gatts_count_cfg and inflates NimBLE's pool sizes.
    return server_->start();
  }

  // Little endian, same sizes as created: setValue() does not reallocate.
  void setLocalFeature(SensorType type, uint32_t feature, uint8_t location) override {
    const int slot = slotIndex(type);
    if (slot < 0 || featureChr_[slot] == nullptr) return;
    const uint8_t bytes[4] = {static_cast<uint8_t>(feature), static_cast<uint8_t>(feature >> 8),
                              static_cast<uint8_t>(feature >> 16),
                              static_cast<uint8_t>(feature >> 24)};
    featureChr_[slot]->setValue(bytes, type == SensorType::POWER ? 4 : 2);
    if (type == SensorType::POWER && locationChr_ != nullptr) locationChr_->setValue(&location, 1);
  }

  // Edits NimBLE's own advertising data (no HCI); start() applies it, also
  // the restart after a host reset (NimBLEAdvertising::onHostSync).
  bool advSetData(const char* name, uint8_t typeMask) override {
    NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
#if BBS_COMPILE_TRAINER
    if (core_->trainer().mirror()) {
      return trainer_.advSet(core_->trainer().table(), name,
                             (typeMask & typeBit(SensorType::HEART_RATE)) != 0);
    }
    adv->enableScanResponse(false);     // after a mirror session
#endif
    adv->clearData();
    bool ok = adv->setName(name);
    for (SensorType type : kTypes) {
      if ((typeMask & typeBit(type)) != 0) {
        ok = adv->addServiceUUID(NimBLEUUID(serviceUuid(type))) && ok;
      }
    }
    return ok;
  }

  uint32_t chipId() override {
    const uint64_t m = ESP.getEfuseMac();
    return (static_cast<uint32_t>((m >> 16) & 0xffu) << 24) |
           (static_cast<uint32_t>((m >> 24) & 0xffu) << 16) |
           (static_cast<uint32_t>((m >> 32) & 0xffu) << 8) |
           static_cast<uint32_t>((m >> 40) & 0xffu);
  }

  uint8_t centralCount() override {
    return server_ != nullptr ? server_->getConnectedCount() : 0;
  }
  bool advActive() override { return ble_gap_adv_active() != 0; }
  bool advStart() override { return NimBLEDevice::getAdvertising()->start(); }
  bool advStop() override { return NimBLEDevice::getAdvertising()->stop(); }

  // notify() without a value: ble_gatts_chr_updated() sends the stored value
  // to subscribed centrals only; no std::vector, no heap.
  void relay(uint8_t slot, const uint8_t* data, uint8_t len) override {
    NimBLECharacteristic* chr = localChr_[slot];
    if (chr == nullptr) return;
    chr->setValue(data, len);
    chr->notify();
  }

 private:
  class ClientCallbacks : public NimBLEClientCallbacks {
   public:
    uint8_t slot = 0;

    void onConnect(NimBLEClient*) override {
      pushConnected(self_->core_->queue(), slot, self_->core_->attemptGen(slot));
    }
    void onConnectFail(NimBLEClient*, int reason) override {
      pushConnectFail(self_->core_->queue(), slot, self_->core_->attemptGen(slot),
                      clampReason(reason));
    }
    void onDisconnect(NimBLEClient*, int reason) override {
      pushDisconnected(self_->core_->queue(), slot, self_->core_->attemptGen(slot),
                       clampReason(reason));
    }
  };

  class ServerCallbacks : public NimBLEServerCallbacks {
   public:
    void onConnect(NimBLEServer*, [[maybe_unused]] NimBLEConnInfo& info) override {
      pushCentralConnect(self_->core_->queue());
#if BBS_COMPILE_TRAINER
      NimBLETrainer::push(TrnEv::APP_CONNECT, nullptr, 0, info.getConnHandle(), info.getMTU());
#endif
    }
    void onDisconnect(NimBLEServer*, [[maybe_unused]] NimBLEConnInfo& info, int reason) override {
      pushCentralDisconnect(self_->core_->queue(), clampReason(reason));
#if BBS_COMPILE_TRAINER
      NimBLETrainer::push(TrnEv::APP_DISCONNECT, nullptr, 0, info.getConnHandle());
#endif
    }
#if BBS_COMPILE_TRAINER
    void onMTUChange(uint16_t mtu, NimBLEConnInfo& info) override {
      NimBLETrainer::push(TrnEv::APP_MTU, nullptr, 0, info.getConnHandle(), mtu);
    }
#endif
  };

  class CharacteristicCallbacks : public NimBLECharacteristicCallbacks {
   public:
    uint8_t slot = 0;

    void onSubscribe(NimBLECharacteristic*, NimBLEConnInfo&, uint16_t subValue) override {
      pushSubscribe(self_->core_->queue(), subValue, slot);
    }
  };

  // Never scans. NimBLE calls onScanEnd(…, BLE_HS_ENOTSYNCED) after every
  // host resync (NimBLEScan::onHostSync).
  class ResetDetector : public NimBLEScanCallbacks {
   public:
    void onScanEnd(const NimBLEScanResults&, int reason) override {
      if (reason == BLE_HS_ENOTSYNCED) pushHostReset(self_->core_->queue());
    }
  };

  static int16_t clampReason(int reason) {
    if (reason > INT16_MAX) return INT16_MAX;
    if (reason < INT16_MIN) return INT16_MIN;
    return static_cast<int16_t>(reason);
  }

  static uint16_t serviceUuid(SensorType type) {
    switch (type) {
      case SensorType::HEART_RATE: return 0x180D;
      case SensorType::SPEED_CADENCE: return 0x1816;
      default: return 0x1818;
    }
  }

  static uint16_t measurementUuid(SensorType type) {
    switch (type) {
      case SensorType::HEART_RATE: return 0x2A37;
      case SensorType::SPEED_CADENCE: return 0x2A5B;
      default: return 0x2A63;
    }
  }

  // CSC Feature, CP Feature.
  static uint16_t featureUuid(SensorType type) {
    return type == SensorType::SPEED_CADENCE ? 0x2A5C : 0x2A65;
  }

  // GATT pass: the first len bytes of a readable characteristic, little endian.
  // False if the service or characteristic is missing, or the read is short.
  static bool readLe(NimBLERemoteService* service, uint16_t uuid, size_t len, uint32_t& out) {
    NimBLERemoteCharacteristic* chr =
        service != nullptr ? service->getCharacteristic(NimBLEUUID(uuid)) : nullptr;
    if (chr == nullptr || !chr->canRead()) return false;
    const NimBLEAttValue value = chr->readValue();
    if (value.size() < len) return false;
    out = 0;
    for (size_t i = 0; i < len; ++i) out |= static_cast<uint32_t>(value[i]) << (8 * i);
    return true;
  }

  // NimBLE host task. cb_arg carries the scan epoch.
  static int gapScanCb(ble_gap_event* event, void* arg) {
    const uint16_t epoch = static_cast<uint16_t>(reinterpret_cast<uintptr_t>(arg));
    Core& core = *self_->core_;
    if (event->type == BLE_GAP_EVENT_DISC) {
      const ble_gap_disc_desc& desc = event->disc;
      uint8_t mac[6];
      for (uint8_t i = 0; i < 6; ++i) mac[i] = desc.addr.val[5 - i];
#if BBS_COMPILE_TRAINER
      core.trainer().capture(mac, desc.addr.type, desc.data, desc.length_data,
                             desc.event_type == BLE_HCI_ADV_RPT_EVTYPE_SCAN_RSP);
#endif
      if (epoch == core.scan().activeDiscEpoch()) {
        // Discovery: upsert under tableMux, no event (§2 copy exception).
        // Fields before a malformed element are whole elements; they count.
        AdFields fields;
        parseAd(desc.data, desc.length_data, fields);
        core.discoveryReport(epoch, mac, desc.addr.type, fields);
        return 0;
      }
      if (core.mode() == Mode::MAC) {
        // Any slot's MAC, else a name-fallback slot's name in this report
        // alone, as in NAME mode.
        AdFields fields{};
        const int slot = core.scanMacRoute(mac, desc.data, desc.length_data, fields);
        if (slot < 0) return 0;
        pushScanMatch(core.queue(), epoch, mac, desc.addr.type, fields.name, fields.nameLen,
                      static_cast<uint8_t>(slot));
        return 0;
      }
      // NAME: this report alone (ADV or SCAN_RSP, no merge); elements before a
      // malformed one are kept.
      AdFields fields;
      parseAd(desc.data, desc.length_data, fields);
      const int slot = core.scanNameMatch(fields.name, fields.nameLen);
      if (slot < 0) return 0;
      pushScanMatch(core.queue(), epoch, mac, desc.addr.type, fields.name, fields.nameLen,
                    static_cast<uint8_t>(slot));
    } else if (event->type == BLE_GAP_EVENT_DISC_COMPLETE) {
      pushScanEnd(core.queue(), epoch, clampReason(event->disc_complete.reason));
    }
    return 0;
  }

  // esp_timer task: only the guarded terminate (§9).
  static void gattTimerCb(void* arg) {
    GattWatchdog& watchdog = static_cast<NimBLEPort*>(arg)->core_->watchdog();
    if (watchdog.onTimer()) ble_gap_terminate(watchdog.connHandle(), BLE_ERR_REM_USER_CONN_TERM);
  }

  static constexpr SensorType kTypes[] = {SensorType::HEART_RATE, SensorType::SPEED_CADENCE,
                                          SensorType::POWER};
  static inline NimBLEPort* self_ = nullptr;
  Core* core_ = nullptr;
  NimBLEClient* clients_[kSlots] = {};
  ClientCallbacks clientCb_[kSlots];
  ResetDetector resetDetector_;
  esp_timer_handle_t gattTimer_ = nullptr;
  NimBLEServer* server_ = nullptr;
  ServerCallbacks serverCb_;
  CharacteristicCallbacks chrCb_[kSlots];
  NimBLECharacteristic* localChr_[kSlots] = {};
  NimBLECharacteristic* featureChr_[kSlots] = {};   // CSC 0x2A5C, CP 0x2A65
  NimBLECharacteristic* locationChr_ = nullptr;      // CP 0x2A5D
#if BBS_COMPILE_TRAINER
  NimBLETrainer trainer_;
#endif
};

}  // namespace internal
}  // namespace BikeSensor
