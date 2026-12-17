//! End-to-end tests against an in-process fake board: two SEDSnet routers
//! connected through the A5 5A envelope over an in-memory byte pipe.

mod common;

use h7_ui::codec::*;
use h7_ui::image::{FirmwareSource, UpdateKind, build_test_bundle, build_test_package};
use h7_ui::ota::{OtaClient, OtaConfig};
use h7_ui::ota_runner::{RunOptions, run_ota, verify_after_reboot};
use h7_ui::session::{BoardPacket, LinkConfig, MemoryTransport, Session, SessionEvent};
use h7_ui::worker::{self, Command, Event, OtaUiEvent};
use std::sync::atomic::AtomicBool;
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

const KEY: [u8; 32] = [0x42; 32];

fn connect(link: &LinkConfig, state: &common::Shared) -> (Session, common::FakeBoard) {
    let (host_end, board_end) = MemoryTransport::pair();
    let board = common::spawn(board_end, link.clone(), state.clone());
    let session = Session::new(Box::new(host_end), link).unwrap();
    (session, board)
}

/// Every periodic status must arrive, not just the odd one: the firmware sends
/// most frames without a header (compact side transport).
fn status_keeps_arriving(link: LinkConfig) {
    let state: common::Shared = Arc::new(Mutex::new(common::BoardState::default()));
    let (mut session, board) = connect(&link, &state);
    session.wait_for_board(Duration::from_secs(5)).unwrap();
    session.take_events();
    let end = Instant::now() + Duration::from_secs(5);
    let mut uptimes = Vec::new();
    while Instant::now() < end {
        session.pump().unwrap();
        for ev in session.take_events() {
            if let SessionEvent::Packet(p) = ev
                && let BoardPacket::Status(s) = p.packet
            {
                uptimes.push(s.uptime_ms);
            }
        }
        std::thread::sleep(Duration::from_millis(2));
    }
    board.stop();
    let gap = uptimes.windows(2).map(|w| w[1] - w[0]).max().unwrap_or(u32::MAX);
    assert!(uptimes.len() >= 15 && gap < 1000, "{} statuses in 5 s, biggest gap {gap} ms", uptimes.len());
}

#[test]
fn status_keeps_arriving_plaintext() {
    status_keeps_arriving(LinkConfig::plain());
}

#[test]
fn status_keeps_arriving_encrypted() {
    status_keeps_arriving(LinkConfig { encrypt: true, key: Some(KEY) });
}

fn ota_end_to_end(link: LinkConfig) {
    let state: common::Shared = Arc::new(Mutex::new(common::BoardState::default()));
    let (mut session, board) = connect(&link, &state);
    session.wait_for_board(Duration::from_secs(5)).unwrap();

    // Telemetry flows board -> host and decodes.
    let st = session
        .wait_for_packet(Duration::from_secs(3), |p| match p {
            BoardPacket::Status(s) => Some(*s),
            _ => None,
        })
        .unwrap();
    assert_eq!(st.active_slot, 0);
    let logs: Vec<_> = session
        .take_events()
        .into_iter()
        .filter_map(|e| if let SessionEvent::Log(l) = e { Some(l) } else { None })
        .collect();
    assert!(logs.iter().any(|l| l.contains("fake board boot")), "{logs:?}");

    // Commands flow host -> board.
    let led = LedCommand::set(0x1FF, 0x055).encode().unwrap();
    let t = *session.types();
    session.send(t.led_command, &led).unwrap();
    let deadline = Instant::now() + Duration::from_secs(3);
    while !state.lock().unwrap().received.iter().any(|(id, p)| *id == t.led_command.as_u32() && *p == led) {
        assert!(Instant::now() < deadline, "LED command never reached the board");
        session.pump().unwrap();
    }

    // OTA from a package: board is on slot A, so slot B's image must be sent.
    let (img_a, img_b) = common::test_images();
    let pkg = build_test_package("1.2.3", (&img_a, 0x9004_0000), (&img_b, 0x9104_0000), None);
    let source = FirmwareSource::from_bytes(pkg).unwrap();
    let mut client = OtaClient::new(source, UpdateKind::Application, OtaConfig::default());
    let cancel = AtomicBool::new(false);
    let mut logs = Vec::new();
    let mut last_progress = None;
    let outcome = run_ota(
        &mut session,
        &mut client,
        &RunOptions::default(),
        &cancel,
        &mut |e| match e {
            h7_ui::ota_runner::OtaEvent::Log(l) => logs.push(l),
            h7_ui::ota_runner::OtaEvent::Progress { progress, .. } => last_progress = Some(progress),
        },
        &mut |_| {},
    )
    .unwrap_or_else(|e| panic!("OTA failed: {e:#}\nlog: {logs:#?}"));
    assert!(outcome.finish_confirmed);
    assert_eq!(outcome.image_slot_base, Some(0x9104_0000));
    let p = last_progress.unwrap();
    assert_eq!(p.acked, img_b.len());
    {
        let s = state.lock().unwrap();
        let (_, bytes) = s.ota.finished.clone().expect("board did not finish");
        assert_eq!(bytes, img_b);
        let n = s.ota.chunk_sizes.len();
        assert!(s.ota.chunk_sizes[..n - 1].iter().all(|&c| c == 448));
    }

    // Every SEDSnet frame (discovery chunks, encrypted payloads, P2P) passed the
    // envelope's trailing-CRC check and stayed within 2048 bytes.
    let stats = session.stats();
    assert_eq!(stats.deframer.crc_errors, 0);
    assert_eq!(stats.deframer.bad_headers, 0);
    assert!(stats.deframer.frames > 50);

    // Board resets ~500 ms after FINISH: the link drops.
    let deadline = Instant::now() + Duration::from_secs(5);
    while session.pump().is_ok() {
        assert!(Instant::now() < deadline, "board never reset");
    }
    drop(session);
    board.stop();

    // Reconnect to the rebooted board and verify the reported slot/version.
    let (mut session, board) = connect(&link, &state);
    let st = session
        .wait_for_packet(Duration::from_secs(5), |p| match p {
            BoardPacket::Status(s) => Some(*s),
            _ => None,
        })
        .unwrap();
    let msg = verify_after_reboot(&outcome, &st).unwrap();
    assert!(msg.contains("slot B v1.2.3.4"), "{msg}");
    assert_eq!(state.lock().unwrap().boots, 2);
    board.stop();
}

#[test]
fn ota_package_plaintext() {
    ota_end_to_end(LinkConfig::plain());
}

#[test]
fn ota_package_encrypted() {
    ota_end_to_end(LinkConfig::encrypted(KEY));
}

#[test]
fn ota_wrong_raw_slot_is_rejected_without_begin() {
    let link = LinkConfig::plain();
    let state: common::Shared = Arc::new(Mutex::new(common::BoardState::default()));
    let (mut session, board) = connect(&link, &state);
    let (img_a, _) = common::test_images();
    let mut client = OtaClient::new(
        FirmwareSource::from_bytes(img_a).unwrap(),
        UpdateKind::Application,
        OtaConfig::default(),
    );
    let err = run_ota(&mut session, &mut client, &RunOptions::default(), &AtomicBool::new(false), &mut |_| {}, &mut |_| {})
        .unwrap_err();
    assert!(format!("{err:#}").contains("wrong slot"), "{err:#}");
    assert!(state.lock().unwrap().ota.begun.is_none());
    board.stop();
}

#[test]
fn ota_cancel_sends_abort() {
    let link = LinkConfig::plain();
    let state: common::Shared = Arc::new(Mutex::new(common::BoardState::default()));
    let (mut session, board) = connect(&link, &state);
    let (_, img_b) = common::test_images();
    let mut client = OtaClient::new(
        FirmwareSource::from_bytes(img_b).unwrap(),
        UpdateKind::Application,
        OtaConfig::default(),
    );
    let cancel = AtomicBool::new(false);
    let st2 = state.clone();
    let err = run_ota(&mut session, &mut client, &RunOptions::default(), &cancel, &mut |_| {}, &mut |_| {
        if st2.lock().unwrap().ota.chunk_requests >= 5 {
            cancel.store(true, std::sync::atomic::Ordering::Relaxed);
        }
    })
    .unwrap_err();
    assert!(format!("{err:#}").contains("cancel"), "{err:#}");
    let deadline = Instant::now() + Duration::from_secs(2);
    while !state.lock().unwrap().ota.aborted {
        assert!(Instant::now() < deadline, "ABORT never reached the board");
        let _ = session.pump();
    }
    board.stop();
}

#[test]
fn bootloader_bundle_over_link() {
    let link = LinkConfig::plain();
    let state: common::Shared = Arc::new(Mutex::new(common::BoardState::default()));
    let (mut session, board) = connect(&link, &state);
    let mut bl: Vec<u8> = (0..3000u32).map(|i| i as u8).collect();
    bl[4..8].copy_from_slice(&0x0800_0301u32.to_le_bytes()); // runs from internal flash
    let bundle = build_test_bundle(3, &bl);
    let mut client = OtaClient::new(
        FirmwareSource::from_bytes(bundle.clone()).unwrap(),
        UpdateKind::Bootloader,
        OtaConfig { chunk_size: 256, ..Default::default() },
    );
    let out = run_ota(&mut session, &mut client, &RunOptions::default(), &AtomicBool::new(false), &mut |_| {}, &mut |_| {})
        .unwrap();
    assert_eq!(out.kind, UpdateKind::Bootloader);
    let s = state.lock().unwrap();
    assert_eq!(s.ota.finished.as_ref().unwrap().1, bundle);
    assert!(s.ota.chunk_sizes.iter().rev().skip(1).all(|&c| c == 256));
    drop(s);
    board.stop();
}

/// The GUI backend: worker thread connects, auto-reconnects across the OTA
/// reboot and verifies the new slot/version.
#[test]
fn worker_ota_with_reconnect_and_verification() {
    let link = LinkConfig::encrypted(KEY);
    let state: common::Shared = Arc::new(Mutex::new(common::BoardState::default()));
    let boards: Arc<Mutex<Vec<common::FakeBoard>>> = Arc::new(Mutex::new(Vec::new()));
    let (st, bd, lk) = (state.clone(), boards.clone(), link.clone());
    let opener: worker::Opener = Box::new(move |_name| {
        let mut b = bd.lock().unwrap();
        // Only one live "USB device" at a time.
        if b.iter().any(|x: &common::FakeBoard| !x.is_finished()) {
            anyhow::bail!("port busy");
        }
        let (host_end, board_end) = MemoryTransport::pair();
        b.push(common::spawn(board_end, lk.clone(), st.clone()));
        Ok(Box::new(host_end) as Box<dyn h7_ui::session::Transport>)
    });
    let w = worker::spawn(opener, Box::new(|| {}));
    w.send(Command::Connect { port: "fake0".into(), link, auto_reconnect: true });

    let wait = |pred: &mut dyn FnMut(&Event) -> bool, secs: u64| -> Vec<Event> {
        let deadline = Instant::now() + Duration::from_secs(secs);
        let mut seen = Vec::new();
        loop {
            let left = deadline.saturating_duration_since(Instant::now());
            assert!(!left.is_zero(), "timeout; events: {:#?}", seen.iter().rev().take(20).collect::<Vec<_>>());
            if let Ok(e) = w.rx.recv_timeout(left) {
                let hit = pred(&e);
                seen.push(e);
                if hit {
                    return seen;
                }
            }
        }
    };
    wait(&mut |e| matches!(e, Event::Packet(p) if matches!(p.packet, BoardPacket::Config(_))), 5);
    wait(&mut |e| matches!(e, Event::BoardDiscovered | Event::Packet(_)), 5);

    let (img_a, img_b) = common::test_images();
    let pkg = build_test_package("1.2.3", (&img_a, 0x9004_0000), (&img_b, 0x9104_0000), None);
    w.send(Command::StartOta {
        source: Box::new(FirmwareSource::from_bytes(pkg).unwrap()),
        kind: UpdateKind::Application,
        cfg: OtaConfig::default(),
    });
    let ev = wait(
        &mut |e| matches!(e, Event::Ota(OtaUiEvent::Transferred(_)) | Event::Ota(OtaUiEvent::Failed(_))),
        30,
    );
    if let Some(Event::Ota(OtaUiEvent::Failed(f))) = ev.last() {
        panic!("OTA failed: {f}");
    }
    let ev = wait(&mut |e| matches!(e, Event::Ota(OtaUiEvent::Verified(_))), 30);
    match ev.last() {
        Some(Event::Ota(OtaUiEvent::Verified(Ok(m)))) => assert!(m.contains("slot B"), "{m}"),
        other => panic!("verification failed: {other:?}"),
    }
    assert!(ev.iter().any(|e| matches!(e, Event::Disconnected(_))));
    assert_eq!(state.lock().unwrap().boots, 2);
    drop(w);
    for b in boards.lock().unwrap().drain(..) {
        b.stop();
    }
}
