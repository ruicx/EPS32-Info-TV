#include "communication/ble_transport.h"

#include <algorithm>
#include <array>

#include "esp_log.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

extern "C" void ble_store_config_init(void);

namespace info_tv {
namespace {
constexpr char kTag[] = "info-tv-ble";
constexpr char kName[] = "info-tv";
constexpr size_t kChunkSize = 244;
constexpr ble_uuid128_t kService = BLE_UUID128_INIT(
    0x18, 0x75, 0xe3, 0x7a, 0xc6, 0x53, 0x6e, 0x97, 0x74, 0x4d, 0xce, 0x32, 0xa0, 0x18, 0x3f, 0x4f);
constexpr ble_uuid128_t kWrite = BLE_UUID128_INIT(
    0x18, 0x75, 0xe3, 0x7a, 0xc6, 0x53, 0x6e, 0x97, 0x74, 0x4d, 0xce, 0x32, 0xa1, 0x18, 0x3f, 0x4f);
constexpr ble_uuid128_t kNotify = BLE_UUID128_INIT(
    0x18, 0x75, 0xe3, 0x7a, 0xc6, 0x53, 0x6e, 0x97, 0x74, 0x4d, 0xce, 0x32, 0xa2, 0x18, 0x3f, 0x4f);
BleTransport* instance = nullptr;  // NimBLE's synchronization callback has no context argument.
}  // namespace

void BleTransport::initialize() {
  receive_ = xStreamBufferCreate(8192, 1);
  if (!receive_) {
    ESP_LOGE(kTag, "Cannot allocate the receive buffer");
    return;
  }
  if (nimble_port_init() != ESP_OK) {
    ESP_LOGE(kTag, "Cannot initialize NimBLE");
    vStreamBufferDelete(receive_);
    receive_ = nullptr;
    return;
  }
  static const auto characteristics = [this] {
    std::array<ble_gatt_chr_def, 3> entries{};
    entries[0].uuid = &kWrite.u;
    entries[0].access_cb = OnWrite;
    entries[0].arg = this;
    entries[0].flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC;
    entries[1].uuid = &kNotify.u;
    entries[1].access_cb = OnWrite;
    entries[1].flags = BLE_GATT_CHR_F_NOTIFY | BLE_GATT_CHR_F_NOTIFY_INDICATE_ENC;
    entries[1].val_handle = &notifyHandle_;
    return entries;
  }();
  static const ble_gatt_svc_def services[] = {
      {BLE_GATT_SVC_TYPE_PRIMARY, &kService.u, nullptr, characteristics.data()},
      {}};
  ble_svc_gap_init();
  ble_svc_gatt_init();
  if (ble_svc_gap_device_name_set(kName) || ble_gatts_count_cfg(services) ||
      ble_gatts_add_svcs(services)) {
    ESP_LOGE(kTag, "Cannot register the GATT service");
    nimble_port_deinit();
    vStreamBufferDelete(receive_);
    receive_ = nullptr;
    return;
  }
  instance = this;
  ble_hs_cfg.sync_cb = OnSync;
  ble_hs_cfg.sm_io_cap = BLE_HS_IO_NO_INPUT_OUTPUT;
  ble_hs_cfg.sm_bonding = 1;
  ble_hs_cfg.sm_sc = 1;
  ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
  ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
  ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
  ble_store_config_init();
  running_.store(true);
  nimble_port_freertos_init(HostTask);
}

void BleTransport::stop() {
  if (!running_.exchange(false)) return;
  if (!nimble_port_stop()) {
    ESP_ERROR_CHECK(nimble_port_deinit());
  } else {
    ESP_LOGE(kTag, "Cannot stop NimBLE before deep sleep");
  }
}

void BleTransport::HostTask(void*) {
  nimble_port_run();
  vTaskDelete(nullptr);
}

void BleTransport::OnSync() {
  instance->Advertise();
}

void BleTransport::Advertise() {
  if (!running_.load()) return;
  uint8_t ownAddressType = 0;
  if (ble_hs_id_infer_auto(0, &ownAddressType)) return;
  ble_hs_adv_fields fields{};
  fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
  fields.uuids128 = &kService;
  fields.num_uuids128 = 1;
  fields.uuids128_is_complete = 1;
  fields.name = reinterpret_cast<const uint8_t*>(kName);
  fields.name_len = sizeof(kName) - 1;
  fields.name_is_complete = 1;
  ble_gap_adv_params params{};
  params.conn_mode = BLE_GAP_CONN_MODE_UND;
  params.disc_mode = BLE_GAP_DISC_MODE_GEN;
  params.itvl_min = 0x30;
  params.itvl_max = 0x60;
  const int fieldsResult = ble_gap_adv_set_fields(&fields);
  const int result = fieldsResult ? fieldsResult :
      ble_gap_adv_start(ownAddressType, nullptr, BLE_HS_FOREVER, &params, OnGap, this);
  if (result) ESP_LOGW(kTag, "Cannot advertise: %d", result);
}

int BleTransport::OnGap(ble_gap_event* event, void* context) {
  auto& transport = *static_cast<BleTransport*>(context);
  switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
      if (event->connect.status == 0) {
        ble_gap_security_initiate(event->connect.conn_handle);
      } else {
        transport.Advertise();
      }
      break;
    case BLE_GAP_EVENT_DISCONNECT:
      transport.subscribed_ = false;
      transport.SetReady(event->disconnect.conn.conn_handle, false);
      transport.Advertise();
      break;
    case BLE_GAP_EVENT_SUBSCRIBE:
      if (event->subscribe.attr_handle == transport.notifyHandle_) {
        transport.subscribed_ = event->subscribe.cur_notify;
        transport.UpdateReady(event->subscribe.conn_handle);
      }
      break;
    case BLE_GAP_EVENT_ENC_CHANGE:
      transport.UpdateReady(event->enc_change.conn_handle);
      break;
  }
  return 0;
}

void BleTransport::UpdateReady(uint16_t connection) {
  ble_gap_conn_desc desc{};
  const bool ready = subscribed_ && ble_gap_conn_find(connection, &desc) == 0 &&
                     desc.sec_state.encrypted && desc.sec_state.bonded;
  SetReady(connection, ready);
}

void BleTransport::SetReady(uint16_t connection, bool ready) {
  const std::lock_guard lock(mutex_);
  if (ready == ready_ && connection == connection_) return;
  xStreamBufferReset(receive_);
  connection_ = connection;
  ready_ = ready;
  generation_ = 0;
}

int BleTransport::OnWrite(uint16_t connection, uint16_t, ble_gatt_access_ctxt* access,
                          void* context) {
  if (access->op != BLE_GATT_ACCESS_OP_WRITE_CHR) return BLE_ATT_ERR_UNLIKELY;
  uint8_t bytes[kChunkSize];
  uint16_t size = 0;
  if (ble_hs_mbuf_to_flat(access->om, bytes, sizeof(bytes), &size) || !size) {
    return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
  }
  auto& transport = *static_cast<BleTransport*>(context);
  const std::lock_guard lock(transport.mutex_);
  if (!transport.ready_ || connection != transport.connection_) {
    return BLE_ATT_ERR_INSUFFICIENT_AUTHOR;
  }
  if (xStreamBufferSpacesAvailable(transport.receive_) < size) {
    return BLE_ATT_ERR_INSUFFICIENT_RES;
  }
  if (!transport.generation_) transport.generation_ = ++transport.sequence_;
  xStreamBufferSend(transport.receive_, bytes, size, 0);
  return 0;
}

uint32_t BleTransport::generation() {
  const std::lock_guard lock(mutex_);
  return generation_;
}

size_t BleTransport::read(uint32_t generation, uint8_t* data, size_t capacity) {
  const std::lock_guard lock(mutex_);
  if (generation != generation_) return 0;
  return xStreamBufferReceive(receive_, data, capacity, 0);
}

bool BleTransport::write(uint32_t generation, const uint8_t* data, size_t size) {
  uint16_t connection;
  {
    const std::lock_guard lock(mutex_);
    if (generation != generation_) return false;
    connection = connection_;
  }
  const uint16_t mtu = ble_att_mtu(connection);
  if (mtu <= 3) return false;
  const size_t chunkSize = std::min<size_t>(mtu - 3, kChunkSize);
  for (size_t offset = 0; offset < size;) {
    const size_t count = std::min(chunkSize, size - offset);
    bool sent = false;
    for (int attempt = 0; attempt < 8 && !sent; ++attempt) {
      if (generation != this->generation()) return false;
      auto* buffer = ble_hs_mbuf_from_flat(data + offset, count);
      const int result = buffer ? ble_gatts_notify_custom(connection, notifyHandle_, buffer) :
                                  BLE_HS_ENOMEM;
      if (result && result != BLE_HS_ENOMEM && result != BLE_HS_EAGAIN && result != BLE_HS_EBUSY)
        return false;
      sent = result == 0;
      if (!sent) vTaskDelay(pdMS_TO_TICKS(5));
    }
    if (!sent) return false;
    offset += count;
  }
  return true;
}
}  // namespace info_tv
