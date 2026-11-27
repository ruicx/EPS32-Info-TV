#pragma once

#include "sdkconfig.h"

#ifdef CONFIG_BT_NIMBLE_ENABLED
#include "communication/ble_transport.h"
#endif
#include "communication/usb_transport.h"

namespace info_tv {
/** Route the protocol through the selected USB or BLE mode. */
class DeviceTransport {
 public:
  /** Read the saved mode, defaulting to USB. */
  static bool loadBluetoothMode();
  /** Save the mode before restarting and report whether it was committed. */
  static bool saveBluetoothMode(bool bluetooth);
  /** Start the selected byte transport. */
  void initialize(bool bluetooth);
  /** Report a new or closed BLE connection so the protocol can resynchronize. */
  bool connectionChanged();
  /** Report whether this poll is routed to BLE. */
  bool usingBluetooth() const;
  /** Read only from the transport selected for this poll. */
  size_t read(uint8_t* data, size_t capacity);
  /** Send feedback on the transport that delivered the command. */
  bool write(const uint8_t* data, size_t size);
  /** Give queued feedback time to reach the host before sleep. */
  void flush();
  /** Stop the radio after committing to deep sleep. */
  void prepareSleep();

 private:
  UsbTransport usb_;
#ifdef CONFIG_BT_NIMBLE_ENABLED
  BleTransport ble_;
  bool bluetooth_ = false;
  uint32_t generation_ = 0;
#endif
};
}  // namespace info_tv
