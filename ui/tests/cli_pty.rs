//! Runs the real `h7-ui` binary (`status`, `ota`) against the fake board over
//! a pseudo-terminal pair, exactly as build tooling would invoke it.
#![cfg(unix)]

mod common;

use h7_ui::image::build_test_package;
use h7_ui::session::Transport;
use serialport::{SerialPort, TTYPort};
use std::io::{self, Read, Write};
use std::process::Command;
use std::sync::{Arc, Mutex};
use std::time::Duration;

struct Pty(TTYPort, std::collections::VecDeque<u8>);

impl Pty {
    fn raw_read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
        match self.0.read(buf) {
            Ok(n) => Ok(n),
            Err(e) if e.kind() == io::ErrorKind::TimedOut || e.kind() == io::ErrorKind::WouldBlock => Ok(0),
            // EIO while no process has the slave side open: keep waiting.
            Err(e) if e.raw_os_error() == Some(5) => {
                std::thread::sleep(Duration::from_millis(2));
                Ok(0)
            }
            Err(e) => Err(e),
        }
    }
}

impl Transport for Pty {
    fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
        if !self.1.is_empty() {
            let n = buf.len().min(self.1.len());
            for (i, b) in self.1.drain(..n).enumerate() {
                buf[i] = b;
            }
            return Ok(n);
        }
        self.raw_read(buf)
    }
    fn write_all(&mut self, mut data: &[u8]) -> io::Result<()> {
        while !data.is_empty() {
            match self.0.write(data) {
                Ok(n) => data = &data[n..],
                Err(e) if e.kind() == io::ErrorKind::TimedOut || e.kind() == io::ErrorKind::WouldBlock => {
                    let mut tmp = [0u8; 4096];
                    let n = self.raw_read(&mut tmp)?;
                    self.1.extend(&tmp[..n]);
                }
                Err(e) => return Err(e),
            }
        }
        Ok(())
    }
}

fn pty_board(state: &common::Shared) -> (common::FakeBoard, TTYPort, String) {
    let (mut master, slave) = TTYPort::pair().expect("pty pair");
    master.set_timeout(Duration::from_millis(2)).unwrap();
    let name = slave.name().expect("pty name");
    // Keep the slave open (unlocked) so the pty stays valid; the CLI opens it again.
    let board = common::spawn(Pty(master, Default::default()), h7_ui::session::LinkConfig::plain(), state.clone());
    (board, slave, name)
}

fn bin() -> Command {
    Command::new(env!("CARGO_BIN_EXE_h7-ui"))
}

#[test]
fn cli_status_and_ota_over_pty() {
    let state: common::Shared = Arc::new(Mutex::new(common::BoardState::default()));

    let (board, _slave, port) = pty_board(&state);
    let out = bin().args(["status", "--port", &port, "--timeout", "10"]).output().unwrap();
    let stdout = String::from_utf8_lossy(&out.stdout);
    assert!(out.status.success(), "status failed: {}\n{}", stdout, String::from_utf8_lossy(&out.stderr));
    assert!(stdout.contains("Active slot") && stdout.contains("1.0.0.0"), "{stdout}");
    board.stop();

    // OTA with a package; --no-wait because the pty cannot "re-enumerate".
    let (img_a, img_b) = common::test_images();
    let pkg = build_test_package("1.2.3", (&img_a, 0x9004_0000), (&img_b, 0x9104_0000), None);
    let dir = std::env::temp_dir().join(format!("h7ui-cli-{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    let pkg_path = dir.join("fw.h7fw");
    std::fs::write(&pkg_path, pkg).unwrap();

    let (board, _slave, port) = pty_board(&state);
    let out = bin()
        .args(["ota", "--port", &port, pkg_path.to_str().unwrap(), "--chunk", "256", "--no-wait"])
        .output()
        .unwrap();
    let stderr = String::from_utf8_lossy(&out.stderr);
    assert!(out.status.success(), "ota failed:\n{stderr}");
    assert!(stderr.contains("transfer complete"), "{stderr}");
    {
        let s = state.lock().unwrap();
        assert_eq!(s.ota.finished.as_ref().map(|f| &f.1), Some(&img_b));
        assert!(s.ota.chunk_sizes.iter().rev().skip(1).all(|&c| c == 256));
    }
    board.stop();

    // A raw image for the wrong slot is refused with a clear message.
    let wrong = dir.join("slotA.launchcore.img");
    std::fs::write(&wrong, &img_a).unwrap();
    let (board, _slave, port) = pty_board(&state);
    let out = bin().args(["ota", "--port", &port, wrong.to_str().unwrap(), "--no-wait"]).output().unwrap();
    let stderr = String::from_utf8_lossy(&out.stderr);
    assert!(!out.status.success());
    assert!(stderr.contains("wrong slot"), "{stderr}");
    board.stop();
    let _ = std::fs::remove_dir_all(dir);
}
