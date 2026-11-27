//! Async byte I/O isolated from business state, with generation-tagged reconnects.

use std::{future::Future, time::Duration};

use anyhow::{Result, bail};
use prost::Message;
use serde_json::{Value, json};
use tokio::{
    io::{AsyncRead, AsyncReadExt, AsyncWrite, AsyncWriteExt},
    sync::{mpsc, watch},
    time::Instant,
};
use tokio_serial::{SerialPortBuilderExt, SerialPortType};

use crate::{
    config::{Settings, Transport},
    protocol::{self, FrameDecoder, pb},
};

#[cfg(windows)]
mod bluetooth;

trait Link {
    const TRANSPORT: Transport;
    const WRITE_TIMEOUT: Duration;

    fn read(&mut self, buffer: &mut [u8]) -> impl Future<Output = Result<usize>> + Send;
    fn write(&mut self, bytes: &[u8]) -> impl Future<Output = Result<()>> + Send;
}

struct StreamLink<R, W>(R, W);

impl<R: AsyncRead + Unpin + Send, W: AsyncWrite + Unpin + Send> Link for StreamLink<R, W> {
    const TRANSPORT: Transport = Transport::Usb;
    const WRITE_TIMEOUT: Duration = Duration::from_millis(500);

    async fn read(&mut self, buffer: &mut [u8]) -> Result<usize> {
        Ok(self.0.read(buffer).await?)
    }

    async fn write(&mut self, bytes: &[u8]) -> Result<()> {
        Ok(self.1.write_all(bytes).await?)
    }
}

/// A connection event tagged so a replaced stream cannot supply stale feedback.
pub enum Event {
    Connected(u64, Transport),
    Feedback(u64, Box<pb::Envelope>),
    Disconnected(u64, String),
}

/// A bounded I/O request from the coordinator.
pub enum Command {
    Send(u64, Box<pb::Envelope>),
    SendBefore(u64, Box<pb::Envelope>, Instant),
    Reconnect(u64),
}

/// List candidates without acquiring any serial handle.
pub fn ports(vid: u16, pid: u16) -> Result<Vec<Value>> {
    Ok(tokio_serial::available_ports()?.into_iter().map(|port| {
        let (vendor, product, serial_number, description) = match port.port_type {
            SerialPortType::UsbPort(usb) => (Some(usb.vid), Some(usb.pid), usb.serial_number, usb.product),
            _ => (None, None, None, None),
        };
        json!({"port":port.port_name,"description":description,"vid":vendor.map(|v| format!("{v:04X}")),"pid":product.map(|p| format!("{p:04X}")),
            "serial_number":serial_number,"candidate":vendor==Some(vid) && product==Some(pid)})
    }).collect())
}

/// Resolve one explicit serial path or exactly one matching USB device.
pub fn resolve(settings: &Settings) -> Result<String> {
    if settings.serial_port != "auto" {
        return Ok(settings.serial_port.clone());
    }
    let candidates: Vec<_> = ports(settings.usb_vid, settings.usb_pid)?
        .into_iter()
        .filter(|p| p["candidate"] == true)
        .collect();
    if candidates.len() != 1 {
        bail!(
            "Expected one matching USB device, found {}",
            candidates.len()
        );
    }
    Ok(candidates[0]["port"]
        .as_str()
        .ok_or_else(|| anyhow::anyhow!("Invalid serial port"))?
        .into())
}

/// Own one duplex stream until cancellation, explicit reconnect, or an I/O failure.
pub async fn run_stream<R, W>(
    read: R,
    write: W,
    generation: u64,
    events: &mpsc::Sender<Event>,
    commands: &mut mpsc::Receiver<Command>,
    stop: &mut watch::Receiver<bool>,
) -> Result<()>
where
    R: AsyncRead + Unpin + Send,
    W: AsyncWrite + Unpin + Send,
{
    run_link(StreamLink(read, write), generation, events, commands, stop).await
}

/// Frame both byte transports and isolate feedback by connection generation.
async fn run_link<L: Link>(
    mut link: L,
    generation: u64,
    events: &mpsc::Sender<Event>,
    commands: &mut mpsc::Receiver<Command>,
    stop: &mut watch::Receiver<bool>,
) -> Result<()> {
    events
        .send(Event::Connected(generation, L::TRANSPORT))
        .await?;
    let mut decoder = FrameDecoder::default();
    let mut buffer = [0u8; 4096];
    loop {
        tokio::select! {
            biased;
            _ = stop.changed() => return Ok(()),
            command = commands.recv() => {
                let (envelope, timeout) = match command {
                    Some(Command::Reconnect(id)) if id == generation => bail!("Coordinator requested reconnect"),
                    Some(Command::Send(id, envelope)) if id == generation => (envelope, L::WRITE_TIMEOUT),
                    Some(Command::SendBefore(id, envelope, deadline)) if id == generation => {
                        let remaining = deadline.saturating_duration_since(Instant::now());
                        if remaining.is_zero() { continue; }
                        (envelope, remaining.min(L::WRITE_TIMEOUT))
                    }
                    None => return Ok(()),
                    _ => continue,
                };
                let bytes = protocol::encode_frame(&envelope.encode_to_vec())?;
                tokio::select! {
                    _ = stop.changed() => return Ok(()),
                    result = tokio::time::timeout(timeout, link.write(&bytes)) => result??,
                }
            },
            count = link.read(&mut buffer) => {
                let count = count?;
                if count == 0 { bail!("Device stream closed"); }
                for payload in decoder.feed(&buffer[..count]) {
                    if let Some(envelope) = protocol::decode_feedback(&payload) {
                        tokio::select! {
                            _ = stop.changed() => return Ok(()),
                            result = events.send(Event::Feedback(generation, Box::new(envelope))) => result?,
                        }
                    }
                }
            }
        }
    }
}

/// Discover, open, and reconnect the configured link while honoring bounded shutdown.
pub async fn run(
    settings: Settings,
    events: mpsc::Sender<Event>,
    mut commands: mpsc::Receiver<Command>,
    mut stop: watch::Receiver<bool>,
) -> Result<()> {
    let mut generation = 0u64;
    let automatic = settings.transport == Transport::Auto;
    let mut kind = if automatic {
        Transport::Usb
    } else {
        settings.transport
    };
    while !*stop.borrow() {
        generation += 1;
        let copy = settings.clone();
        let attempt = async {
            if kind == Transport::Bluetooth {
                #[cfg(windows)]
                {
                    use anyhow::Context;
                    let discovery_timeout = Duration::from_secs(if automatic { 8 } else { 12 });
                    let link = tokio::select! {
                        _ = stop.changed() => return Ok(()),
                        result = tokio::time::timeout(discovery_timeout, bluetooth::BluetoothLink::open()) => {
                            result.context("Timed out looking for the paired Bluetooth display")??
                        },
                    };
                    return run_link(link, generation, &events, &mut commands, &mut stop).await;
                }
                #[cfg(not(windows))]
                bail!("The Bluetooth transport requires Windows");
            }
            let path = tokio::task::spawn_blocking(move || resolve(&copy)).await??;
            let stream = tokio_serial::new(path, 115200)
                .dtr_on_open(false)
                .open_native_async()?;
            // Disable control-line reset behavior before protocol discovery.
            use tokio_serial::SerialPort;
            let mut stream = stream;
            stream.write_data_terminal_ready(false)?;
            stream.write_request_to_send(false)?;
            // Purging an async Windows handle aborts Tokio's already-pending read.
            // Framing and session checks discard stale input without cancelling I/O.
            let (read, write) = tokio::io::split(stream);
            run_stream(read, write, generation, &events, &mut commands, &mut stop).await
        }
        .await;
        if *stop.borrow() {
            break;
        }
        if automatic {
            kind = if kind == Transport::Usb {
                Transport::Bluetooth
            } else {
                Transport::Usb
            };
        }
        let reason = attempt
            .err()
            .map_or_else(|| "Device connection ended".into(), |e| e.to_string());
        tokio::select! {
            _ = stop.changed() => break,
            result = events.send(Event::Disconnected(generation, reason)) => result?,
        }
        tokio::select! {
            _ = stop.changed() => break,
            _ = tokio::time::sleep(Duration::from_secs(1)) => {},
        }
    }
    Ok(())
}
