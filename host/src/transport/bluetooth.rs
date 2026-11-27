//! Windows GATT transport for a display paired through Windows Settings.

use std::{
    sync::{
        Arc,
        atomic::{AtomicBool, Ordering},
    },
    time::Duration,
};

use anyhow::{Context, Result, ensure};
use tokio::sync::mpsc;
use windows::{
    Devices::{
        Bluetooth::{
            Advertisement::{
                BluetoothLEAdvertisementReceivedEventArgs, BluetoothLEAdvertisementWatcher,
            },
            BluetoothCacheMode, BluetoothConnectionStatus, BluetoothLEDevice,
            GenericAttributeProfile::{
                GattCharacteristic, GattClientCharacteristicConfigurationDescriptorValue,
                GattCommunicationStatus, GattDeviceService, GattProtectionLevel, GattSession,
                GattValueChangedEventArgs, GattWriteOption,
            },
        },
        Enumeration::{DeviceInformation, DeviceInformationKind},
    },
    Foundation::TypedEventHandler,
    Storage::Streams::{DataReader, DataWriter},
    core::{GUID, IInspectable},
};

use super::Link;

const NAME: &str = "info-tv";
const SERVICE: GUID = GUID::from_u128(0x4f3f18a0_32ce_4d74_976e_53c67ae37518);
const WRITE: GUID = GUID::from_u128(0x4f3f18a1_32ce_4d74_976e_53c67ae37518);
const NOTIFY: GUID = GUID::from_u128(0x4f3f18a2_32ce_4d74_976e_53c67ae37518);
const MAX_CHUNK: usize = 244;

/// Wait for a sleeping display to advertise before starting uncached GATT discovery.
struct Advertisement(BluetoothLEAdvertisementWatcher, i64);

impl Advertisement {
    async fn wait_for(address: u64) -> Result<()> {
        let watcher = BluetoothLEAdvertisementWatcher::new()?;
        watcher
            .AdvertisementFilter()?
            .Advertisement()?
            .ServiceUuids()?
            .Append(SERVICE)?;
        let (found, mut received) = mpsc::channel(1);
        let token = watcher.Received(&TypedEventHandler::<
            BluetoothLEAdvertisementWatcher,
            BluetoothLEAdvertisementReceivedEventArgs,
        >::new(move |_, args| {
            if let Some(args) = args.as_ref()
                && args.BluetoothAddress()? == address
            {
                let _ = found.try_send(());
            }
            Ok(())
        }))?;
        let watch = Self(watcher, token);
        watch.0.Start()?;
        received.recv().await.context("Bluetooth scan ended")
    }
}

impl Drop for Advertisement {
    fn drop(&mut self) {
        let _ = self.0.Stop();
        let _ = self.0.RemoveReceived(self.1);
    }
}

/// Own the Windows GATT handles and bounded notification queue for one connection.
pub(super) struct BluetoothLink {
    device: BluetoothLEDevice,
    service: GattDeviceService,
    session: GattSession,
    write: GattCharacteristic,
    notify: GattCharacteristic,
    notification_token: Option<i64>,
    connection_token: Option<i64>,
    incoming: mpsc::Receiver<Vec<u8>>,
    failed: Arc<AtomicBool>,
}

impl BluetoothLink {
    /// Find the paired display, verify its service, and subscribe before protocol Hello.
    pub(super) async fn open() -> Result<Self> {
        let selector = BluetoothLEDevice::GetDeviceSelectorFromPairingState(true)?;
        let devices = DeviceInformation::FindAllAsyncWithKindAqsFilterAndAdditionalProperties(
            &selector,
            None,
            DeviceInformationKind::AssociationEndpoint,
        )?
        .await?;
        let mut id = None;
        for index in 0..devices.Size()? {
            let info = devices.GetAt(index)?;
            if info.Name()? == NAME {
                ensure!(
                    id.is_none(),
                    "More than one Bluetooth display named {NAME} is paired"
                );
                id = Some(info.Id()?);
            }
        }
        let id = id.context("Pair the Bluetooth device info-tv in Windows Settings")?;
        let device = BluetoothLEDevice::FromIdAsync(&id)?.await?;
        if device.ConnectionStatus()? != BluetoothConnectionStatus::Connected {
            Advertisement::wait_for(device.BluetoothAddress()?).await?;
        }
        // Windows can reject UUID-filtered uncached discovery with ERROR_BAD_COMMAND.
        let result = device
            .GetGattServicesWithCacheModeAsync(BluetoothCacheMode::Uncached)?
            .await?;
        check_status(result.Status()?, "discover display services")?;
        let mut service = None;
        for candidate in result.Services()? {
            if candidate.Uuid()? == SERVICE {
                service = Some(candidate);
                break;
            }
        }
        let service = service.context("Bluetooth display service missing")?;
        let result = service
            .GetCharacteristicsWithCacheModeAsync(BluetoothCacheMode::Cached)?
            .await?;
        check_status(result.Status()?, "discover display characteristics")?;
        let mut write = None;
        let mut notify = None;
        for characteristic in result.Characteristics()? {
            match characteristic.Uuid()? {
                WRITE => write = Some(characteristic),
                NOTIFY => notify = Some(characteristic),
                _ => {}
            }
        }
        let write = write.context("Bluetooth display write characteristic missing")?;
        let notify = notify.context("Bluetooth display notification characteristic missing")?;
        write.SetProtectionLevel(GattProtectionLevel::EncryptionRequired)?;
        notify.SetProtectionLevel(GattProtectionLevel::EncryptionRequired)?;
        let (sender, incoming) = mpsc::channel(32);
        let mut link = Self {
            session: service.Session()?,
            device,
            service,
            write,
            notify,
            notification_token: None,
            connection_token: None,
            incoming,
            failed: Arc::new(AtomicBool::new(false)),
        };
        let notifications = sender.clone();
        let failed = Arc::clone(&link.failed);
        link.notification_token =
            Some(link.notify.ValueChanged(&TypedEventHandler::<
                GattCharacteristic,
                GattValueChangedEventArgs,
            >::new(move |_, args| {
                if let Some(args) = args.as_ref() {
                    let reader = DataReader::FromBuffer(&args.CharacteristicValue()?)?;
                    let length = reader.UnconsumedBufferLength()? as usize;
                    if (1..=MAX_CHUNK).contains(&length) {
                        let mut bytes = vec![0; length];
                        reader.ReadBytes(&mut bytes)?;
                        if notifications.try_send(bytes).is_ok() {
                            return Ok(());
                        }
                    }
                    failed.store(true, Ordering::Release);
                    let _ = notifications.try_send(Vec::new());
                }
                Ok(())
            }))?);
        link.connection_token =
            Some(link.device.ConnectionStatusChanged(&TypedEventHandler::<
                BluetoothLEDevice,
                IInspectable,
            >::new(move |device, _| {
                if let Some(device) = device.as_ref()
                    && device.ConnectionStatus()? == BluetoothConnectionStatus::Disconnected
                {
                    let _ = sender.try_send(Vec::new());
                }
                Ok(())
            }))?);
        let status = link
            .notify
            .WriteClientCharacteristicConfigurationDescriptorAsync(
                GattClientCharacteristicConfigurationDescriptorValue::Notify,
            )?
            .await?;
        check_status(status, "subscribe to display feedback")?;
        Ok(link)
    }
}

impl Link for BluetoothLink {
    const TRANSPORT: crate::config::Transport = crate::config::Transport::Bluetooth;
    const WRITE_TIMEOUT: Duration = Duration::from_secs(8);

    async fn read(&mut self, buffer: &mut [u8]) -> Result<usize> {
        let bytes = self
            .incoming
            .recv()
            .await
            .context("Bluetooth feedback channel ended")?;
        ensure!(
            !self.failed.load(Ordering::Acquire),
            "Bluetooth feedback was lost"
        );
        buffer[..bytes.len()].copy_from_slice(&bytes);
        Ok(bytes.len())
    }

    async fn write(&mut self, bytes: &[u8]) -> Result<()> {
        let mtu = usize::from(self.session.MaxPduSize()?);
        ensure!(mtu > 3, "Bluetooth ATT MTU is invalid");
        for chunk in bytes.chunks((mtu - 3).min(MAX_CHUNK)) {
            let operation = {
                let writer = DataWriter::new()?;
                writer.WriteBytes(chunk)?;
                self.write.WriteValueWithResultAndOptionAsync(
                    &writer.DetachBuffer()?,
                    GattWriteOption::WriteWithResponse,
                )?
            };
            let result = operation.await?;
            check_status(result.Status()?, "write to display")?;
        }
        Ok(())
    }
}

impl Drop for BluetoothLink {
    fn drop(&mut self) {
        if let Some(token) = self.notification_token {
            let _ = self.notify.RemoveValueChanged(token);
        }
        if let Some(token) = self.connection_token {
            let _ = self.device.RemoveConnectionStatusChanged(token);
        }
        let _ = self.service.Close();
        let _ = self.device.Close();
    }
}

/// Convert GATT protocol failures into a reconnectable I/O error.
fn check_status(status: GattCommunicationStatus, operation: &str) -> Result<()> {
    ensure!(
        status == GattCommunicationStatus::Success,
        "Cannot {operation}: {status:?}"
    );
    Ok(())
}
