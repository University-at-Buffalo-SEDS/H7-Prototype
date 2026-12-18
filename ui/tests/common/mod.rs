//! In-process fake H7 board: a SEDSnet router (hostname "H7") behind the A5 5A
//! envelope on an in-memory transport, implementing the OTA service on port
//! 4510 (via `h7_ui::ota::FakeOtaBoard`) plus a few board -> host packets.

#![allow(dead_code)]

use h7_ui::codec::*;
use h7_ui::framing::{Deframer, LinkFrame, encode_frame};
use h7_ui::ota::{FakeOtaBoard, OTA_PORT, OP_FINISH, RESPONSE_FLAG};
use h7_ui::schema;
use h7_ui::session::{LinkConfig, Transport, make_router};
use sedsnet::router::{EndpointHandler, P2pStreamEventKind, RouterSideOptions};
use std::collections::VecDeque;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

#[derive(Default)]
pub struct BoardState {
    pub ota: FakeOtaBoard,
    /// (data type id, payload) received on H7_PROTOTYPE.
    pub received: Vec<(u32, Vec<u8>)>,
    pub boots: u32,
    pub config: H7Config,
    pub send_status_now: bool,
    pub send_config_now: bool,
    pub reset_at: Option<Instant>,
    pub ota_requests: u32,
}


/// The side the firmware opens with `seds_router_add_side_packed_small_packets`
/// (`PackedSideMode::SmallPackets`). Written out here, not taken from
/// `session::side_options`, so a UI that cannot read it fails the tests.
pub fn firmware_side_options() -> RouterSideOptions {
    RouterSideOptions {
        reliable_enabled: true,
        header_template_enabled: true,
        max_frame_bytes: 2048,
        ..RouterSideOptions::default()
    }
}

pub type Shared = Arc<Mutex<BoardState>>;

pub struct FakeBoard {
    pub stop: Arc<AtomicBool>,
    pub join: Option<std::thread::JoinHandle<()>>,
}

impl FakeBoard {
    pub fn stop(mut self) {
        self.stop.store(true, Ordering::Relaxed);
        if let Some(j) = self.join.take() {
            let _ = j.join();
        }
    }
    pub fn is_finished(&self) -> bool {
        self.join.as_ref().is_none_or(|j| j.is_finished())
    }
}

/// Run one "boot" of the fake board on `transport` until stopped or it resets
/// after a successful FINISH (the transport is then dropped, like USB going away).
pub fn spawn(mut transport: impl Transport + 'static, link: LinkConfig, state: Shared) -> FakeBoard {
    let stop = Arc::new(AtomicBool::new(false));
    let stop2 = stop.clone();
    let join = std::thread::spawn(move || {
        let types = schema::types().unwrap();
        let boot_time = Instant::now();
        state.lock().unwrap().boots += 1;
        let st_h = state.clone();
        let handler = EndpointHandler::new_packet_handler(types.ep_board, move |pkt| {
            let mut s = st_h.lock().unwrap();
            let ty = pkt.data_type();
            s.received.push((ty.as_u32(), pkt.payload().to_vec()));
            if ty == types.system_command
                && let Ok(op) = decode_system_command(pkt.payload())
            {
                match op {
                    SystemOp::SendStatus => s.send_status_now = true,
                    SystemOp::SendConfig => s.send_config_now = true,
                    _ => {}
                }
            }
            if ty == types.config_set
                && let Ok(c) = H7Config::decode(pkt.payload())
                && c.validate().is_ok()
            {
                s.config = c;
                s.send_config_now = true;
            }
            Ok(())
        });
        let router = Arc::new(make_router(schema::BOARD_HOSTNAME, vec![handler], &link).unwrap());
        let outbox = Arc::new(Mutex::new(VecDeque::<Vec<u8>>::new()));
        let ob = outbox.clone();
        let side = router.add_side_packed_with_options(
            "usb",
            move |b: &[u8]| {
                ob.lock().unwrap().push_back(b.to_vec());
                Ok(())
            },
            firmware_side_options(),
        );
        let r2 = router.clone();
        let st_o = state.clone();
        router
            .bind_p2p_stream_port(OTA_PORT, move |ev| {
                if ev.kind != P2pStreamEventKind::Data {
                    return Ok(());
                }
                let mut s = st_o.lock().unwrap();
                s.ota_requests += 1;
                if let Some(resp) = s.ota.handle(ev.payload) {
                    if resp[0] == OP_FINISH | RESPONSE_FLAG && resp[1] == 0 {
                        s.reset_at = Some(Instant::now() + Duration::from_millis(500));
                    }
                    drop(s);
                    r2.send_p2p_stream(ev.stream_id, &resp)?;
                }
                Ok(())
            })
            .unwrap();
        let _ = router.announce_discovery();
        let mut deframer = Deframer::new();
        let mut buf = vec![0u8; 8192];
        let mut next_status = Instant::now();
        let mut sent_log = false;
        loop {
            if stop2.load(Ordering::Relaxed) {
                break;
            }
            let reset_at = state.lock().unwrap().reset_at;
            if reset_at.is_some_and(|t| Instant::now() >= t) {
                let mut s = state.lock().unwrap();
                s.reset_at = None;
                s.ota.reboot();
                break; // drop transport: USB disconnect
            }
            match transport.read(&mut buf) {
                Ok(n) => {
                    for f in deframer.push(&buf[..n]) {
                        if let LinkFrame::Sedsnet(b) = f {
                            let _ = router.rx_packed_from_side(&b, side);
                        }
                    }
                }
                Err(_) => break,
            }
            let (status_now, config_now, cfg) = {
                let mut s = state.lock().unwrap();
                let r = (s.send_status_now, s.send_config_now, s.config);
                s.send_status_now = false;
                s.send_config_now = false;
                r
            };
            if status_now || Instant::now() >= next_status {
                next_status = Instant::now() + Duration::from_millis(200);
                let st = {
                    let s = state.lock().unwrap();
                    H7Status {
                        active_slot: s.ota.active_slot,
                        flags: status_flags::HYPERRAM_OK | status_flags::HYPERFLASH_OK,
                        uptime_ms: boot_time.elapsed().as_millis() as u32,
                        app_version: s.ota.active_app_version,
                        bootloader_version: s.ota.bootloader_version,
                        mcu_temp_c: 41.0,
                        vref_v: 3.0,
                        ..Default::default()
                    }
                };
                let _ = router.log::<u8>(types.status, &st.encode());
                let _ = router.log::<u8>(types.adc_samples, &encode_adc_samples(&[0.1, 0.2, 0.3, 0.4]));
            }
            if config_now {
                let _ = router.log::<u8>(types.config, &cfg.encode());
            }
            let _ = router.periodic(0);
            let frames: Vec<_> = outbox.lock().unwrap().drain(..).collect();
            for f in frames {
                if transport.write_all(&encode_frame(&f).unwrap()).is_err() {
                    return;
                }
            }
            if !sent_log {
                sent_log = true;
                let _ = transport.write_all(&h7_ui::framing::encode_log("fake board boot\n").unwrap());
            }
        }
    });
    FakeBoard { stop, join: Some(join) }
}

/// Send arbitrary packets from a running board? Tests use the status stream.
pub fn test_images() -> (Vec<u8>, Vec<u8>) {
    let payload: Vec<u8> = (0..20_000u32).map(|i| (i * 31 % 251) as u8).collect();
    let a = h7_ui::image::build_test_image(0x9004_0000, [1, 2, 3, 4], &payload, 0x400);
    let b = h7_ui::image::build_test_image(0x9104_0000, [1, 2, 3, 4], &payload, 0x400);
    (a, b)
}
