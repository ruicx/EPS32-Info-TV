#include "communication/device_transport.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#ifdef CONFIG_BT_NIMBLE_ENABLED
#include "esp_log.h"
#include "nvs_flash.h"
#endif

namespace info_tv {
#ifdef CONFIG_BT_NIMBLE_ENABLED
namespace {
constexpr char kTag[] = "info-tv-mode";
constexpr char kNamespace[] = "info-tv";
constexpr char kModeKey[] = "bluetooth";
}
#endif

bool DeviceTransport::loadBluetoothMode() {
#ifdef CONFIG_BT_NIMBLE_ENABLED
  const auto initResult = nvs_flash_init();
  if (initResult != ESP_OK) {
    ESP_LOGE(kTag, "Cannot initialize NVS: %s", esp_err_to_name(initResult));
    return false;
  }
  nvs_handle_t handle;
  auto result = nvs_open(kNamespace, NVS_READONLY, &handle);
  uint8_t enabled = 0;
  if (result == ESP_OK) {
    result = nvs_get_u8(handle, kModeKey, &enabled);
    nvs_close(handle);
  }
  if (result != ESP_OK && result != ESP_ERR_NVS_NOT_FOUND) {
    ESP_LOGE(kTag, "Cannot read transport mode: %s", esp_err_to_name(result));
  }
  return result == ESP_OK && enabled == 1;
#else
  return false;
#endif
}

bool DeviceTransport::saveBluetoothMode(bool bluetooth) {
#ifdef CONFIG_BT_NIMBLE_ENABLED
  nvs_handle_t handle;
  auto result = nvs_open(kNamespace, NVS_READWRITE, &handle);
  if (result == ESP_OK) {
    result = nvs_set_u8(handle, kModeKey, bluetooth);
    if (result == ESP_OK) result = nvs_commit(handle);
    nvs_close(handle);
  }
  if (result != ESP_OK) {
    ESP_LOGE(kTag, "Cannot save transport mode: %s", esp_err_to_name(result));
  }
  return result == ESP_OK;
#else
  (void)bluetooth;
  return false;
#endif
}

void DeviceTransport::initialize(bool bluetooth) {
#ifdef CONFIG_BT_NIMBLE_ENABLED
  bluetooth_ = bluetooth;
  if (bluetooth_) {
    ble_.initialize();
    return;
  }
#else
  (void)bluetooth;
#endif
  usb_.initialize();
}

bool DeviceTransport::connectionChanged() {
#ifdef CONFIG_BT_NIMBLE_ENABLED
  if (!bluetooth_) return false;
  const uint32_t current = ble_.generation();
  if (generation_ != current) {
    generation_ = current;
    return true;
  }
#endif
  return false;
}

bool DeviceTransport::usingBluetooth() const {
#ifdef CONFIG_BT_NIMBLE_ENABLED
  return bluetooth_;
#else
  return false;
#endif
}

size_t DeviceTransport::read(uint8_t* data, size_t capacity) {
#ifdef CONFIG_BT_NIMBLE_ENABLED
  if (bluetooth_) {
    vTaskDelay(pdMS_TO_TICKS(generation_ ? 1 : 10));
    return generation_ ? ble_.read(generation_, data, capacity) : 0;
  }
#endif
  return usb_.read(data, capacity);
}

bool DeviceTransport::write(const uint8_t* data, size_t size) {
#ifdef CONFIG_BT_NIMBLE_ENABLED
  if (bluetooth_) return generation_ && ble_.write(generation_, data, size);
#endif
  return usb_.write(data, size);
}

void DeviceTransport::flush() {
#ifdef CONFIG_BT_NIMBLE_ENABLED
  if (bluetooth_) {
    // Notifications are queued by NimBLE. Give the controller time to send the
    // final power feedback before the link is taken down.
    if (generation_) vTaskDelay(pdMS_TO_TICKS(60));
    return;
  }
#endif
  usb_.flush();
}

void DeviceTransport::prepareSleep() {
#ifdef CONFIG_BT_NIMBLE_ENABLED
  if (bluetooth_) ble_.stop();
#endif
}
}  // namespace info_tv
