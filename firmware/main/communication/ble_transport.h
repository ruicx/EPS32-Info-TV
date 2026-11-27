#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

#include "freertos/FreeRTOS.h"
#include "freertos/stream_buffer.h"

struct ble_gap_event;
struct ble_gatt_access_ctxt;

namespace info_tv {
/** Carry the framed protocol over encrypted GATT writes and notifications. */
class BleTransport {
 public:
  /** Register the GATT service and start the NimBLE task. */
  void initialize();
  /** Stop and release the radio before deep sleep. */
  void stop();
  /** Identify the current subscribed connection, or return zero. */
  uint32_t generation();
  /** Consume bytes only from the requested connection. */
  size_t read(uint32_t generation, uint8_t* data, size_t capacity);
  /** Send a frame in notifications sized for the negotiated ATT MTU. */
  bool write(uint32_t generation, const uint8_t* data, size_t size);

 private:
  /** Run the NimBLE event loop on its own task. */
  static void HostTask(void*);
  /** Advertise after the controller and GATT server are ready. */
  static void OnSync();
  /** Handle advertising, changes in security, subscription, and disconnect. */
  static int OnGap(ble_gap_event* event, void* context);
  /** Admit an entire ATT write into the bounded receive buffer. */
  static int OnWrite(uint16_t connection, uint16_t attribute, ble_gatt_access_ctxt* access,
                     void* context);
  /** Start discoverable advertising with the service UUID and device name. */
  void Advertise();
  /** Update stream ownership and clear queued bytes when the link changes. */
  void SetReady(uint16_t connection, bool ready);
  /** Check encryption and bonding before enabling bidirectional traffic. */
  void UpdateReady(uint16_t connection);

  std::mutex mutex_;
  StreamBufferHandle_t receive_ = nullptr;
  uint32_t generation_ = 0;
  uint32_t sequence_ = 0;
  uint16_t connection_ = 0;
  uint16_t notifyHandle_ = 0;
  bool ready_ = false;
  bool subscribed_ = false;
  std::atomic<bool> running_{false};
};
}  // namespace info_tv
