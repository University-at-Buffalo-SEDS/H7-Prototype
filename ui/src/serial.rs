//! USB CDC serial transport and port discovery.

use crate::schema::{USB_PID, USB_VID};
use crate::session::Transport;
use anyhow::{Context, Result, anyhow};
use std::io::{self, Read, Write};
use std::time::Duration;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct PortInfo {
    pub name: String,
    pub description: String,
    /// VID 0x0483 / PID 0x5740.
    pub is_h7: bool,
}

pub fn list_ports() -> Vec<PortInfo> {
    let mut out: Vec<PortInfo> = serialport::available_ports()
        .unwrap_or_default()
        .into_iter()
        .map(|p| {
            let (description, is_h7) = match &p.port_type {
                serialport::SerialPortType::UsbPort(u) => {
                    let is = u.vid == USB_VID && u.pid == USB_PID;
                    let product = u.product.clone().unwrap_or_default();
                    let d = format!(
                        "USB {:04x}:{:04x} {}{}",
                        u.vid,
                        u.pid,
                        product,
                        u.serial_number.as_deref().map(|s| format!(" [{s}]")).unwrap_or_default()
                    );
                    (if is { format!("H7 Prototype - {d}") } else { d }, is)
                }
                serialport::SerialPortType::BluetoothPort => ("Bluetooth".into(), false),
                serialport::SerialPortType::PciPort => ("PCI".into(), false),
                serialport::SerialPortType::Unknown => (String::new(), false),
            };
            PortInfo { name: p.port_name, description, is_h7 }
        })
        .collect();
    // On macOS every device appears as both /dev/tty.* and /dev/cu.*; prefer cu.
    if cfg!(target_os = "macos") {
        out.retain(|p| !p.name.starts_with("/dev/tty."));
    }
    out.sort_by_key(|p| (!p.is_h7, p.name.clone()));
    out
}

/// First port that looks like the board.
pub fn find_board_port() -> Option<String> {
    list_ports().into_iter().find(|p| p.is_h7).map(|p| p.name)
}

pub fn port_exists(name: &str) -> bool {
    list_ports().iter().any(|p| p.name == name) || std::path::Path::new(name).exists()
}

/// Resolve an explicit port or auto-detect the board.
pub fn resolve_port(port: Option<&str>) -> Result<String> {
    match port {
        Some(p) => Ok(p.to_string()),
        None => find_board_port().ok_or_else(|| {
            anyhow!("no H7 Prototype (USB {USB_VID:04x}:{USB_PID:04x}) found; pass --port")
        }),
    }
}

enum Port {
    Serial(Box<dyn serialport::SerialPort>),
    /// Pseudo-terminal opened as a plain non-blocking file (simulators,
    /// socat, tests); macOS ptys reject serialport's baud-rate ioctl.
    #[cfg(unix)]
    File(std::fs::File),
}

pub struct SerialTransport {
    port: Port,
    /// Bytes read while a write was stalled (avoids write/write deadlock on
    /// small kernel buffers); returned by `read` first.
    rx_pending: std::collections::VecDeque<u8>,
}

impl SerialTransport {
    pub fn open(name: &str) -> Result<Self> {
        // CDC-ACM ignores line settings; baud is nominal.
        match serialport::new(name, 115_200).timeout(Duration::from_millis(5)).open() {
            Ok(mut port) => {
                let _ = port.write_data_terminal_ready(true);
                let _ = port.write_request_to_send(true);
                let _ = port.clear(serialport::ClearBuffer::All);
                Ok(Self { port: Port::Serial(port), rx_pending: Default::default() })
            }
            #[cfg(unix)]
            Err(e) if is_pty(name) => {
                use std::os::unix::fs::OpenOptionsExt;
                let f = std::fs::OpenOptions::new()
                    .read(true)
                    .write(true)
                    .custom_flags(libc::O_NONBLOCK | libc::O_NOCTTY)
                    .open(name)
                    .with_context(|| format!("opening pseudo-terminal {name} (serialport: {e})"))?;
                Ok(Self { port: Port::File(f), rx_pending: Default::default() })
            }
            Err(e) => Err(anyhow!(e)).with_context(|| format!("opening serial port {name}")),
        }
    }
}

#[cfg(unix)]
fn is_pty(name: &str) -> bool {
    name.starts_with("/dev/ttys") || name.starts_with("/dev/pts/")
}

impl SerialTransport {
    fn raw_read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
        let r = match &mut self.port {
            Port::Serial(p) => p.read(buf),
            #[cfg(unix)]
            Port::File(f) => match f.read(buf) {
                Err(e) if e.kind() == io::ErrorKind::WouldBlock => {
                    std::thread::sleep(Duration::from_millis(2));
                    Ok(0)
                }
                Ok(0) => Err(io::Error::new(io::ErrorKind::BrokenPipe, "pseudo-terminal closed")),
                r => r,
            },
        };
        match r {
            Ok(0) => Ok(0),
            Ok(n) => Ok(n),
            Err(e) if e.kind() == io::ErrorKind::TimedOut || e.kind() == io::ErrorKind::WouldBlock => Ok(0),
            Err(e) if e.kind() == io::ErrorKind::Interrupted => Ok(0),
            Err(e) => Err(e),
        }
    }

    /// While a write is stalled, keep receiving so the peer can drain its writes.
    fn drain_while_stalled(&mut self) -> io::Result<()> {
        let mut tmp = [0u8; 4096];
        let n = self.raw_read(&mut tmp)?;
        self.rx_pending.extend(&tmp[..n]);
        Ok(())
    }
}

impl Transport for SerialTransport {
    fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
        if !self.rx_pending.is_empty() {
            let n = buf.len().min(self.rx_pending.len());
            for (i, b) in self.rx_pending.drain(..n).enumerate() {
                buf[i] = b;
            }
            return Ok(n);
        }
        self.raw_read(buf)
    }
    fn write_all(&mut self, data: &[u8]) -> io::Result<()> {
        let mut rest = data;
        let mut stalls = 0;
        while !rest.is_empty() {
            let r = match &mut self.port {
                Port::Serial(p) => p.write(rest),
                #[cfg(unix)]
                Port::File(f) => match f.write(rest) {
                    Err(e) if e.kind() == io::ErrorKind::WouldBlock => {
                        std::thread::sleep(Duration::from_millis(1));
                        Ok(0)
                    }
                    r => r,
                },
            };
            match r {
                Ok(0) => {
                    stalls += 1;
                    self.drain_while_stalled()?;
                    if stalls > 2000 {
                        return Err(io::Error::new(io::ErrorKind::TimedOut, "serial write stalled"));
                    }
                }
                Ok(n) => {
                    rest = &rest[n..];
                    stalls = 0;
                }
                Err(e) if e.kind() == io::ErrorKind::TimedOut || e.kind() == io::ErrorKind::Interrupted => {
                    stalls += 1;
                    self.drain_while_stalled()?;
                    if stalls > 2000 {
                        return Err(io::Error::new(io::ErrorKind::TimedOut, "serial write stalled"));
                    }
                }
                Err(e) => return Err(e),
            }
        }
        match &mut self.port {
            Port::Serial(p) => p.flush(),
            #[cfg(unix)]
            Port::File(f) => f.flush(),
        }
    }
}
