//! OTA over a SEDSnet P2P stream (docs/protocol.md section 4).
//!
//! This module is transport-free: [`OtaClient`] is a state machine that turns
//! responses / timeouts into the next request, and [`FakeOtaBoard`] is a
//! reference responder used by tests (and the in-process fake board).

use crate::codec::{format_packed_version, slot_name};
use crate::image::{FirmwareSource, LaunchCoreBundle, LaunchCoreImage, SelectedImage, UpdateKind};
use std::time::Duration;

pub const OTA_PORT: u16 = 4510;
pub const OP_BEGIN: u8 = 0x01;
pub const OP_CHUNK: u8 = 0x02;
pub const OP_FINISH: u8 = 0x03;
pub const OP_ABORT: u8 = 0x04;
pub const OP_STATUS: u8 = 0x05;
pub const RESPONSE_FLAG: u8 = 0x80;
pub const RESPONSE_LEN: usize = 32;
pub const KIND_APPLICATION: u8 = 0;
pub const KIND_BUNDLE: u8 = 1;
pub const DEFAULT_CHUNK: usize = 448;
pub const CHUNK_ALIGN: usize = 32;
pub const MAX_CHUNK: usize = 448;

pub mod status {
    pub const OK: u8 = 0;
    pub const BAD_MESSAGE: u8 = 1;
    pub const BAD_STATE: u8 = 2;
    pub const BAD_OFFSET: u8 = 3;
    pub const NO_SPACE: u8 = 4;
    pub const STORAGE_ERROR: u8 = 5;
    pub const BAD_IMAGE: u8 = 6;
    pub const INTERNAL: u8 = 7;
    pub const WRONG_SLOT: u8 = 8;
}

pub fn status_name(s: u8) -> &'static str {
    match s {
        0 => "ok",
        1 => "bad message",
        2 => "bad state",
        3 => "bad offset",
        4 => "no space",
        5 => "storage error",
        6 => "bad image",
        7 => "internal error",
        8 => "image linked for the wrong slot (send the other variant)",
        _ => "unknown status",
    }
}

pub fn op_name(op: u8) -> &'static str {
    match op & !RESPONSE_FLAG {
        OP_BEGIN => "BEGIN",
        OP_CHUNK => "CHUNK",
        OP_FINISH => "FINISH",
        OP_ABORT => "ABORT",
        OP_STATUS => "STATUS",
        _ => "?",
    }
}

// ---------------------------------------------------------------------------
// Messages
// ---------------------------------------------------------------------------

pub fn encode_status() -> Vec<u8> {
    vec![OP_STATUS]
}
pub fn encode_begin(total_len: u32, kind: u8) -> Vec<u8> {
    let mut v = vec![OP_BEGIN];
    v.extend(total_len.to_le_bytes());
    v.push(kind);
    v
}
pub fn encode_chunk(offset: u32, data: &[u8]) -> Vec<u8> {
    let mut v = Vec::with_capacity(5 + data.len());
    v.push(OP_CHUNK);
    v.extend(offset.to_le_bytes());
    v.extend_from_slice(data);
    v
}
pub fn encode_finish() -> Vec<u8> {
    vec![OP_FINISH]
}
pub fn encode_abort() -> Vec<u8> {
    vec![OP_ABORT]
}

#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct OtaResponse {
    /// Request op with bit 7 set.
    pub op: u8,
    pub status: u8,
    pub expected_offset: u32,
    pub max_chunk: u32,
    pub active_slot: u8,
    pub target_slot: u8,
    /// 0: one bootloader, no first stage. Else 1 (A) or 2 (B) runs, +4 on trial.
    pub bootloader_copies: u8,
    pub target_slot_base: u32,
    pub active_app_version: u32,
    pub bootloader_version: u32,
}

impl OtaResponse {
    pub fn decode(b: &[u8]) -> Result<Self, String> {
        if b.len() != RESPONSE_LEN {
            return Err(format!("OTA response is {} bytes; expected {RESPONSE_LEN}", b.len()));
        }
        if b[0] & RESPONSE_FLAG == 0 {
            return Err(format!("OTA response op 0x{:02x} lacks the response flag", b[0]));
        }
        let u32_at = |o: usize| u32::from_le_bytes(b[o..o + 4].try_into().unwrap());
        Ok(Self {
            op: b[0],
            status: b[1],
            expected_offset: u32_at(4),
            max_chunk: u32_at(8),
            active_slot: b[12],
            target_slot: b[13],
            bootloader_copies: b[14],
            target_slot_base: u32_at(16),
            active_app_version: u32_at(20),
            bootloader_version: u32_at(24),
        })
    }

    pub fn encode(&self) -> Vec<u8> {
        let mut v = vec![0u8; RESPONSE_LEN];
        v[0] = self.op;
        v[1] = self.status;
        v[4..8].copy_from_slice(&self.expected_offset.to_le_bytes());
        v[8..12].copy_from_slice(&self.max_chunk.to_le_bytes());
        v[12] = self.active_slot;
        v[13] = self.target_slot;
        v[14] = self.bootloader_copies;
        v[16..20].copy_from_slice(&self.target_slot_base.to_le_bytes());
        v[20..24].copy_from_slice(&self.active_app_version.to_le_bytes());
        v[24..28].copy_from_slice(&self.bootloader_version.to_le_bytes());
        v
    }

    pub fn summary(&self) -> String {
        format!(
            "active slot {} (app {}), target slot {} @0x{:08x}, bootloader {}, max_chunk {}",
            slot_name(self.active_slot),
            format_packed_version(self.active_app_version),
            slot_name(self.target_slot),
            self.target_slot_base,
            self.bootloader_version,
            self.max_chunk
        )
    }
}

// ---------------------------------------------------------------------------
// Client state machine
// ---------------------------------------------------------------------------

#[derive(Debug, Clone)]
pub struct OtaConfig {
    /// Requested CHUNK data size (rounded down to a multiple of 32, capped by max_chunk).
    pub chunk_size: usize,
    /// Response timeout for STATUS/CHUNK. The firmware erases a flash sector
    /// whenever a chunk enters it, so some answers are late; that only costs a
    /// repeated chunk.
    pub response_timeout: Duration,
    /// The CHUNK that starts an image makes the board erase twice before it
    /// answers: the update record (internal flash) and the slot's first sector.
    /// That is the first chunk, or one further on in a combined bundle.
    pub erase_timeout: Duration,
    /// BEGIN may erase the target slot; allow longer.
    pub begin_timeout: Duration,
    /// FINISH validates (CRC + SHA-256) the whole image; allow longer.
    pub finish_timeout: Duration,
    /// Retries per request after a timeout.
    pub max_retries: u32,
}

impl Default for OtaConfig {
    fn default() -> Self {
        Self {
            chunk_size: DEFAULT_CHUNK,
            response_timeout: Duration::from_millis(2000),
            erase_timeout: Duration::from_secs(10),
            begin_timeout: Duration::from_secs(30),
            finish_timeout: Duration::from_secs(30),
            max_retries: 5,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum OtaPhase {
    Idle,
    Status,
    Begin,
    Transfer,
    Finish,
    Done,
    Failed,
    Aborted,
}

#[derive(Debug, Clone)]
pub enum OtaStep {
    /// Send this request and wait (up to `OtaClient::timeout()`) for a response.
    Send(Vec<u8>),
    /// Keep waiting; the response was unrelated.
    Wait,
    Done(OtaOutcome),
    Failed(String),
}

#[derive(Debug, Clone)]
pub struct OtaOutcome {
    pub kind: UpdateKind,
    pub bytes_sent: usize,
    pub image_version: u32,
    pub image_version_string: String,
    pub image_slot_base: Option<u32>,
    /// The bootloader version, when one was sent.
    pub bootloader_version: Option<u32>,
    /// STATUS response captured before BEGIN.
    pub before: OtaResponse,
    /// False when FINISH timed out (the board may already be rebooting).
    pub finish_confirmed: bool,
    pub retries: u32,
}

#[derive(Debug, Clone, Copy, Default)]
pub struct OtaProgress {
    pub acked: usize,
    pub total: usize,
    pub retries: u32,
}

pub struct OtaClient {
    cfg: OtaConfig,
    source: FirmwareSource,
    kind: UpdateKind,
    phase: OtaPhase,
    image: Option<SelectedImage>,
    before: Option<OtaResponse>,
    max_chunk: usize,
    offset: usize,
    inflight_end: usize,
    high_water: usize,
    last_request: Vec<u8>,
    attempts: u32,
    total_retries: u32,
    log: Vec<String>,
    began: bool,
}

impl OtaClient {
    pub fn new(source: FirmwareSource, kind: UpdateKind, cfg: OtaConfig) -> Self {
        Self {
            cfg,
            source,
            kind,
            phase: OtaPhase::Idle,
            image: None,
            before: None,
            max_chunk: MAX_CHUNK,
            offset: 0,
            inflight_end: 0,
            high_water: 0,
            last_request: Vec::new(),
            attempts: 0,
            total_retries: 0,
            log: Vec::new(),
            began: false,
        }
    }

    pub fn phase(&self) -> OtaPhase {
        self.phase
    }
    pub fn image(&self) -> Option<&SelectedImage> {
        self.image.as_ref()
    }
    pub fn board_status(&self) -> Option<&OtaResponse> {
        self.before.as_ref()
    }
    /// Messages describing notable events (drained by the caller).
    pub fn take_log(&mut self) -> Vec<String> {
        std::mem::take(&mut self.log)
    }
    pub fn progress(&self) -> OtaProgress {
        OtaProgress {
            acked: self.offset,
            total: self.image.as_ref().map_or(0, |i| i.bytes.len()),
            retries: self.total_retries,
        }
    }
    pub fn timeout(&self) -> Duration {
        match self.phase {
            OtaPhase::Begin => self.cfg.begin_timeout,
            OtaPhase::Finish => self.cfg.finish_timeout,
            OtaPhase::Transfer if self.offset == 0 || self.kind == UpdateKind::Combined => {
                self.cfg.erase_timeout.max(self.cfg.response_timeout)
            }
            _ => self.cfg.response_timeout,
        }
    }
    pub fn is_active(&self) -> bool {
        matches!(self.phase, OtaPhase::Status | OtaPhase::Begin | OtaPhase::Transfer | OtaPhase::Finish)
    }
    /// True once BEGIN has been accepted and the transfer has not completed
    /// (an ABORT is then meaningful).
    pub fn began(&self) -> bool {
        self.began
    }

    fn send(&mut self, req: Vec<u8>) -> OtaStep {
        self.last_request = req.clone();
        self.attempts = 0;
        OtaStep::Send(req)
    }

    fn fail(&mut self, msg: String) -> OtaStep {
        self.phase = OtaPhase::Failed;
        OtaStep::Failed(msg)
    }

    pub fn start(&mut self) -> OtaStep {
        self.phase = OtaPhase::Status;
        self.send(encode_status())
    }

    fn chunk_len(&self) -> usize {
        let mut n = self.cfg.chunk_size.min(self.max_chunk);
        n -= n % CHUNK_ALIGN;
        n.max(CHUNK_ALIGN)
    }

    fn next_chunk(&mut self) -> OtaStep {
        let img_len = self.image.as_ref().map_or(0, |i| i.bytes.len());
        if self.offset >= img_len {
            self.phase = OtaPhase::Finish;
            return self.send(encode_finish());
        }
        let end = (self.offset + self.chunk_len()).min(img_len);
        self.inflight_end = end;
        self.high_water = self.high_water.max(end);
        let req = {
            let img = self.image.as_ref().unwrap();
            encode_chunk(self.offset as u32, &img.bytes[self.offset..end])
        };
        self.send(req)
    }

    /// The caller abandons the transfer; returns the ABORT request to send
    /// (only meaningful if BEGIN was accepted).
    pub fn abort(&mut self) -> Option<Vec<u8>> {
        let began = self.began;
        self.began = false;
        self.phase = OtaPhase::Aborted;
        began.then(encode_abort)
    }

    pub fn on_timeout(&mut self) -> OtaStep {
        if !self.is_active() {
            return OtaStep::Wait;
        }
        if self.attempts >= self.cfg.max_retries {
            if self.phase == OtaPhase::Finish {
                // The OK may have been lost while the board reset.
                return self.finish_outcome(false);
            }
            let what = op_name(self.last_request[0]);
            return self.fail(format!(
                "no response to {what} after {} attempts (offset {})",
                self.attempts + 1,
                self.offset
            ));
        }
        self.attempts += 1;
        self.total_retries += 1;
        self.log.push(format!(
            "timeout waiting for {} response; retry {}/{}",
            op_name(self.last_request[0]),
            self.attempts,
            self.cfg.max_retries
        ));
        OtaStep::Send(self.last_request.clone())
    }

    fn finish_outcome(&mut self, confirmed: bool) -> OtaStep {
        self.phase = OtaPhase::Done;
        self.began = false;
        let img = self.image.as_ref().unwrap();
        OtaStep::Done(OtaOutcome {
            kind: self.kind,
            bytes_sent: img.bytes.len(),
            image_version: img.version,
            image_version_string: img.version_string(),
            image_slot_base: img.slot_base,
            bootloader_version: img.bootloader_version,
            before: self.before.unwrap_or_default(),
            finish_confirmed: confirmed,
            retries: self.total_retries,
        })
    }

    pub fn on_response(&mut self, payload: &[u8]) -> OtaStep {
        let resp = match OtaResponse::decode(payload) {
            Ok(r) => r,
            Err(e) => {
                self.log.push(format!("ignoring malformed response: {e}"));
                return OtaStep::Wait;
            }
        };
        if !self.is_active() || self.last_request.is_empty() || resp.op != self.last_request[0] | RESPONSE_FLAG {
            self.log.push(format!("ignoring unexpected {} response", op_name(resp.op)));
            return OtaStep::Wait;
        }
        if resp.max_chunk != 0 {
            self.max_chunk = (resp.max_chunk as usize).min(MAX_CHUNK);
        }
        match self.phase {
            OtaPhase::Status => {
                if resp.status != status::OK {
                    return self.fail(format!("STATUS rejected: {}", status_name(resp.status)));
                }
                self.before = Some(resp);
                let skip = self.source.bootloader_skipped(resp.bootloader_version, resp.bootloader_copies != 0);
                match (self.kind, skip) {
                    (UpdateKind::Combined, Some(why)) => {
                        self.log.push(format!("{why}; sending only the application"));
                        self.kind = UpdateKind::Application;
                    }
                    (UpdateKind::Bootloader, Some(why)) => return self.fail(why),
                    _ => {}
                }
                let image = match self.source.select(self.kind, resp.target_slot_base) {
                    Ok(i) => i,
                    Err(e) => return self.fail(format!("{e:#}")),
                };
                self.log.push(format!("board: {}", resp.summary()));
                self.log.push(format!("sending {}", image.description));
                let kind = match self.kind {
                    UpdateKind::Application => KIND_APPLICATION,
                    UpdateKind::Bootloader | UpdateKind::Combined => KIND_BUNDLE,
                };
                let len = image.bytes.len() as u32;
                self.image = Some(image);
                self.phase = OtaPhase::Begin;
                self.send(encode_begin(len, kind))
            }
            OtaPhase::Begin => {
                if resp.status == status::NO_SPACE && self.kind == UpdateKind::Combined {
                    // Firmware from before combined updates.
                    self.log.push("the board cannot take both at once yet; sending only the application (run the update again for the bootloader)".into());
                    self.kind = UpdateKind::Application;
                    let image = match self.source.select(self.kind, resp.target_slot_base) {
                        Ok(i) => i,
                        Err(e) => return self.fail(format!("{e:#}")),
                    };
                    let len = image.bytes.len() as u32;
                    self.image = Some(image);
                    return self.send(encode_begin(len, KIND_APPLICATION));
                }
                if resp.status != status::OK {
                    return self.fail(format!("BEGIN rejected: {}", status_name(resp.status)));
                }
                if resp.expected_offset != 0 {
                    return self.fail(format!("BEGIN accepted at offset {}; expected 0", resp.expected_offset));
                }
                self.phase = OtaPhase::Transfer;
                self.began = true;
                self.offset = 0;
                self.high_water = 0;
                self.next_chunk()
            }
            OtaPhase::Transfer => {
                let total = self.image.as_ref().unwrap().bytes.len();
                let exp = resp.expected_offset as usize;
                match resp.status {
                    // The chunk is written. BAD_OFFSET says so too, when the
                    // board answers our second copy and the first OK was lost.
                    status::OK | status::BAD_OFFSET if exp == self.inflight_end => {
                        self.offset = exp;
                        self.next_chunk()
                    }
                    // The board waits for the chunk already on its way: this is
                    // a late answer to an earlier copy. Sending again here would
                    // keep one more request in flight for the rest of the update.
                    status::OK | status::BAD_OFFSET if exp == self.offset => OtaStep::Wait,
                    status::OK | status::BAD_OFFSET if self.resync_ok(exp, total) && self.total_retries < 1000 => {
                        self.log.push(format!("board expects offset {exp}; resuming there"));
                        self.total_retries += 1;
                        self.offset = exp;
                        self.next_chunk()
                    }
                    status::OK => self.fail(format!(
                        "board acknowledged offset {exp}, expected {}",
                        self.inflight_end
                    )),
                    status::BAD_OFFSET => self.fail(format!(
                        "CHUNK at offset {} rejected: bad offset (board expects {exp})",
                        self.offset
                    )),
                    s => self.fail(format!("CHUNK at offset {} rejected: {}", self.offset, status_name(s))),
                }
            }
            OtaPhase::Finish => {
                if resp.status != status::OK {
                    return self.fail(format!("FINISH rejected: {}", status_name(resp.status)));
                }
                self.finish_outcome(true)
            }
            _ => OtaStep::Wait,
        }
    }

    fn resync_ok(&self, exp: usize, total: usize) -> bool {
        exp <= self.high_water && exp <= total && (exp.is_multiple_of(CHUNK_ALIGN) || exp == total)
    }
}

// ---------------------------------------------------------------------------
// Reference responder (fake board)
// ---------------------------------------------------------------------------

/// A reference implementation of the board-side OTA service, used by tests.
#[derive(Debug, Clone)]
pub struct FakeOtaBoard {
    pub active_slot: u8,
    pub slot_bases: [u32; 2],
    pub active_app_version: u32,
    pub bootloader_version: u32,
    pub bootloader_copies: u8,
    pub max_chunk: u32,
    pub begun: Option<u8>,
    pub expected: u32,
    pub total: u32,
    pub buffer: Vec<u8>,
    /// Set when FINISH succeeded: (kind, bytes).
    pub finished: Option<(u8, Vec<u8>)>,
    pub aborted: bool,
    /// Drop (do not answer) the Nth CHUNK request (1-based); for retry tests.
    pub drop_chunk_numbers: Vec<u32>,
    pub chunk_requests: u32,
    pub chunk_sizes: Vec<usize>,
    /// Firmware from before combined updates: a bundle must fit the 128 KiB staging area.
    pub old_firmware: bool,
}

impl Default for FakeOtaBoard {
    fn default() -> Self {
        Self {
            active_slot: 0,
            slot_bases: [0x9004_0000, 0x9104_0000],
            active_app_version: crate::codec::pack_version(1, 0, 0, 0),
            bootloader_version: 2,
            bootloader_copies: 0,
            max_chunk: MAX_CHUNK as u32,
            begun: None,
            expected: 0,
            total: 0,
            buffer: Vec::new(),
            finished: None,
            aborted: false,
            drop_chunk_numbers: Vec::new(),
            chunk_requests: 0,
            chunk_sizes: Vec::new(),
            old_firmware: false,
        }
    }
}

impl FakeOtaBoard {
    pub fn target_slot(&self) -> u8 {
        1 - self.active_slot.min(1)
    }

    fn resp(&self, op: u8, status: u8) -> Vec<u8> {
        OtaResponse {
            op: op | RESPONSE_FLAG,
            status,
            expected_offset: self.expected,
            max_chunk: self.max_chunk,
            active_slot: self.active_slot,
            target_slot: self.target_slot(),
            bootloader_copies: self.bootloader_copies,
            target_slot_base: self.slot_bases[self.target_slot() as usize],
            active_app_version: self.active_app_version,
            bootloader_version: self.bootloader_version,
        }
        .encode()
    }

    /// Handle one request; `None` means "no response" (simulated loss).
    pub fn handle(&mut self, req: &[u8]) -> Option<Vec<u8>> {
        let Some(&op) = req.first() else {
            return Some(self.resp(0, status::BAD_MESSAGE));
        };
        let st = match op {
            OP_STATUS if req.len() == 1 => status::OK,
            OP_BEGIN if req.len() == 6 => {
                let total = u32::from_le_bytes(req[1..5].try_into().unwrap());
                let kind = req[5];
                if kind > 1 || total == 0 {
                    status::BAD_MESSAGE
                } else if total > 32 * 1024 * 1024 || (self.old_firmware && kind == KIND_BUNDLE && total > 128 * 1024) {
                    status::NO_SPACE
                } else {
                    self.begun = Some(kind);
                    self.total = total;
                    self.expected = 0;
                    self.buffer.clear();
                    self.finished = None;
                    status::OK
                }
            }
            OP_CHUNK if req.len() >= 6 => {
                self.chunk_requests += 1;
                if self.drop_chunk_numbers.contains(&self.chunk_requests) {
                    // Apply the chunk but lose the response.
                    let _ = self.apply_chunk(req);
                    return None;
                }
                self.apply_chunk(req)
            }
            OP_FINISH if req.len() == 1 => self.finish(),
            OP_ABORT if req.len() == 1 => {
                self.begun = None;
                self.aborted = true;
                self.buffer.clear();
                self.expected = 0;
                status::OK
            }
            _ => status::BAD_MESSAGE,
        };
        Some(self.resp(op, st))
    }

    fn apply_chunk(&mut self, req: &[u8]) -> u8 {
        let Some(kind) = self.begun else { return status::BAD_STATE };
        let offset = u32::from_le_bytes(req[1..5].try_into().unwrap());
        let data = &req[5..];
        if offset != self.expected || offset % 32 != 0 {
            return status::BAD_OFFSET;
        }
        let end = offset as usize + data.len();
        let is_last = end as u32 == self.total;
        if data.len() > self.max_chunk as usize || end as u32 > self.total || (!is_last && !data.len().is_multiple_of(32)) {
            return status::BAD_MESSAGE;
        }
        if offset == 0 && kind == KIND_APPLICATION && data.len() >= 72 {
            let base = u32::from_le_bytes(data[68..72].try_into().unwrap());
            if base != self.slot_bases[self.target_slot() as usize] {
                return status::WRONG_SLOT;
            }
        }
        self.chunk_sizes.push(data.len());
        self.buffer.extend_from_slice(data);
        self.expected = end as u32;
        status::OK
    }

    fn finish(&mut self) -> u8 {
        let Some(kind) = self.begun else { return status::BAD_STATE };
        if self.expected != self.total {
            return status::BAD_STATE;
        }
        let ok = match kind {
            KIND_APPLICATION => LaunchCoreImage::parse(self.buffer.clone())
                .map(|i| i.header.slot_base_addr == self.slot_bases[self.target_slot() as usize])
                .unwrap_or(false),
            _ => LaunchCoreBundle::parse(self.buffer.clone())
                .map(|b| match b.app() {
                    Ok(Some(app)) => app.header.slot_base_addr == self.slot_bases[self.target_slot() as usize],
                    _ => b.header.bootloader_version > self.bootloader_version,
                })
                .unwrap_or(false),
        };
        if !ok {
            return status::BAD_IMAGE;
        }
        self.finished = Some((kind, std::mem::take(&mut self.buffer)));
        self.begun = None;
        status::OK
    }

    /// Simulate the reboot after a successful FINISH.
    pub fn reboot(&mut self) {
        if let Some((kind, bytes)) = self.finished.take() {
            if kind == KIND_APPLICATION {
                if let Ok(img) = LaunchCoreImage::parse(bytes) {
                    self.active_slot = self.target_slot();
                    self.active_app_version = img.header.packed_version();
                }
            } else if let Ok(b) = LaunchCoreBundle::parse(bytes) {
                if let Ok(Some(app)) = b.app() {
                    self.active_slot = self.target_slot();
                    self.active_app_version = app.header.packed_version();
                }
                self.bootloader_version = self.bootloader_version.max(b.header.bootloader_version);
            }
        }
        self.expected = 0;
        self.total = 0;
        self.begun = None;
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::image::{build_test_bundle, build_test_image, build_test_package};

    const A: u32 = 0x9004_0000;
    const B: u32 = 0x9104_0000;

    fn run(client: &mut OtaClient, board: &mut FakeOtaBoard) -> Result<OtaOutcome, String> {
        let mut step = client.start();
        for _ in 0..100_000 {
            step = match step {
                OtaStep::Send(req) => match board.handle(&req) {
                    Some(resp) => client.on_response(&resp),
                    None => client.on_timeout(),
                },
                OtaStep::Wait => client.on_timeout(),
                OtaStep::Done(o) => return Ok(o),
                OtaStep::Failed(e) => return Err(e),
            };
        }
        panic!("did not terminate");
    }

    fn payload(n: usize) -> Vec<u8> {
        (0..n).map(|i| (i ^ (i >> 8)) as u8).collect()
    }

    /// A bootloader linked for internal flash, as boards without a first stage have it.
    fn bootloader(n: usize) -> Vec<u8> {
        let mut b = payload(n);
        b[4..8].copy_from_slice(&0x0800_0301u32.to_le_bytes());
        b
    }

    #[test]
    fn response_layout() {
        let r = OtaResponse {
            op: 0x82,
            status: 3,
            expected_offset: 0x1234,
            max_chunk: 448,
            active_slot: 1,
            target_slot: 0,
            bootloader_copies: 2,
            target_slot_base: A,
            active_app_version: 0x01020304,
            bootloader_version: 9,
        };
        let b = r.encode();
        assert_eq!(b.len(), 32);
        assert_eq!(&b[..4], &[0x82, 3, 0, 0]);
        assert_eq!(&b[4..8], &0x1234u32.to_le_bytes());
        assert_eq!(&b[8..12], &448u32.to_le_bytes());
        assert_eq!(&b[12..16], &[1, 0, 2, 0]);
        assert_eq!(&b[16..20], &A.to_le_bytes());
        assert_eq!(&b[20..24], &0x01020304u32.to_le_bytes());
        assert_eq!(&b[24..28], &9u32.to_le_bytes());
        assert_eq!(OtaResponse::decode(&b).unwrap(), r);
        assert!(OtaResponse::decode(&b[..31]).is_err());
        assert_eq!(encode_begin(1000, 1), vec![1, 0xE8, 0x03, 0, 0, 1]);
        assert_eq!(encode_chunk(64, &[9, 9]), vec![2, 64, 0, 0, 0, 9, 9]);
    }

    #[test]
    fn package_update_picks_inactive_slot_and_chunks_aligned() {
        let ia = build_test_image(A, [2, 0, 0, 1], &payload(5000), 0x200);
        let ib = build_test_image(B, [2, 0, 0, 1], &payload(5000), 0x200);
        let pkg = FirmwareSource::from_bytes(build_test_package("2.0.0", (&ia, A), (&ib, B), None)).unwrap();
        let mut board = FakeOtaBoard::default(); // active A -> target B
        let mut c = OtaClient::new(pkg, UpdateKind::Application, OtaConfig::default());
        let out = run(&mut c, &mut board).unwrap();
        assert!(out.finish_confirmed);
        assert_eq!(out.image_slot_base, Some(B));
        let (kind, bytes) = board.finished.clone().unwrap();
        assert_eq!(kind, KIND_APPLICATION);
        assert_eq!(bytes, ib);
        let n = board.chunk_sizes.len();
        assert!(board.chunk_sizes[..n - 1].iter().all(|&s| s == 448));
        board.reboot();
        assert_eq!(board.active_slot, 1);
        assert_eq!(format_packed_version(board.active_app_version), "2.0.0.1");
    }

    #[test]
    fn respects_smaller_max_chunk_and_custom_chunk() {
        let ia = build_test_image(B, [1, 1, 0, 0], &payload(3000), 0x200);
        let mut board = FakeOtaBoard { max_chunk: 100, ..Default::default() };
        let cfg = OtaConfig { chunk_size: 400, ..Default::default() };
        let mut c = OtaClient::new(FirmwareSource::from_bytes(ia.clone()).unwrap(), UpdateKind::Application, cfg);
        run(&mut c, &mut board).unwrap();
        // First chunk is sent before max_chunk is known? No: STATUS reports it.
        assert!(board.chunk_sizes.iter().rev().skip(1).all(|&s| s == 96), "{:?}", board.chunk_sizes);
        assert_eq!(board.finished.unwrap().1, ia);
    }

    #[test]
    fn raw_image_for_wrong_slot_fails_before_begin() {
        let ia = build_test_image(A, [1, 0, 0, 0], &payload(100), 0x200);
        let mut board = FakeOtaBoard::default(); // target B
        let mut c = OtaClient::new(FirmwareSource::from_bytes(ia).unwrap(), UpdateKind::Application, OtaConfig::default());
        let err = run(&mut c, &mut board).unwrap_err();
        assert!(err.contains("wrong slot"), "{err}");
        assert!(board.begun.is_none());
    }

    #[test]
    fn lost_responses_are_retried_and_resynced() {
        let ib = build_test_image(B, [1, 0, 0, 0], &payload(4000), 0x200);
        let mut board = FakeOtaBoard { drop_chunk_numbers: vec![2, 5, 6], ..Default::default() };
        let mut c = OtaClient::new(FirmwareSource::from_bytes(ib.clone()).unwrap(), UpdateKind::Application, OtaConfig::default());
        let out = run(&mut c, &mut board).unwrap();
        assert!(out.retries >= 3);
        assert_eq!(board.finished.unwrap().1, ib);
    }

    /// The board is slow to answer the chunks numbered in `slow`, so the client
    /// times out and sends each again; the board then answers both copies.
    fn run_slow_board(slow: &[u32], image: &[u8]) -> (Result<OtaOutcome, String>, FakeOtaBoard) {
        let mut board = FakeOtaBoard::default();
        let src = FirmwareSource::from_bytes(image.to_vec()).unwrap();
        let mut c = OtaClient::new(src, UpdateKind::Application, OtaConfig::default());
        let mut to_board = std::collections::VecDeque::new();
        let mut sent = 0;
        let mut step = c.start();
        for _ in 0..100_000 {
            match step {
                OtaStep::Send(req) => {
                    let first = c.attempts == 0 && req[0] == OP_CHUNK;
                    to_board.push_back(req);
                    if first {
                        sent += 1;
                        if slow.contains(&sent) {
                            step = c.on_timeout();
                            continue;
                        }
                    }
                }
                OtaStep::Wait => {}
                OtaStep::Done(o) => return (Ok(o), board),
                OtaStep::Failed(e) => return (Err(e), board),
            }
            step = match to_board.pop_front() {
                Some(req) => c.on_response(&board.handle(&req).unwrap()),
                None => c.on_timeout(),
            };
        }
        panic!("did not terminate");
    }

    #[test]
    fn late_answers_do_not_multiply_requests() {
        let ib = build_test_image(B, [1, 0, 0, 0], &payload(800_000), 0x400);
        let (out, board) = run_slow_board(&[1, 40, 41, 900], &ib);
        assert_eq!(out.unwrap().retries, 4);
        let chunks = ib.len().div_ceil(DEFAULT_CHUNK) as u32;
        assert_eq!(board.chunk_requests, chunks + 4);
        assert_eq!(board.finished.unwrap().1, ib);
    }

    #[test]
    fn the_chunk_that_erases_twice_gets_more_time() {
        let ib = build_test_image(B, [1, 0, 0, 0], &payload(4000), 0x200);
        let mut board = FakeOtaBoard::default();
        let cfg = OtaConfig::default();
        let mut c = OtaClient::new(FirmwareSource::from_bytes(ib).unwrap(), UpdateKind::Application, cfg.clone());
        let mut step = c.start();
        let mut chunks = Vec::new();
        while let OtaStep::Send(req) = step {
            if req[0] == OP_CHUNK {
                chunks.push(c.timeout());
            }
            step = c.on_response(&board.handle(&req).unwrap());
        }
        assert!(matches!(step, OtaStep::Done(_)));
        assert_eq!(chunks[0], cfg.erase_timeout);
        assert!(chunks.len() > 2 && chunks[1..].iter().all(|t| *t == cfg.response_timeout));
    }

    #[test]
    fn gives_up_after_max_retries() {
        let ib = build_test_image(B, [1, 0, 0, 0], &payload(4000), 0x200);
        let mut board = FakeOtaBoard { drop_chunk_numbers: (3..100).collect(), ..Default::default() };
        let cfg = OtaConfig { max_retries: 2, ..Default::default() };
        let mut c = OtaClient::new(FirmwareSource::from_bytes(ib).unwrap(), UpdateKind::Application, cfg);
        let err = run(&mut c, &mut board).unwrap_err();
        assert!(err.contains("no response to CHUNK"), "{err}");
        assert_eq!(c.abort(), Some(encode_abort()));
    }

    #[test]
    fn bootloader_bundle_update() {
        let bundle = build_test_bundle(3, &bootloader(2000));
        let mut board = FakeOtaBoard::default();
        let mut c = OtaClient::new(FirmwareSource::from_bytes(bundle.clone()).unwrap(), UpdateKind::Bootloader, OtaConfig::default());
        let out = run(&mut c, &mut board).unwrap();
        assert_eq!(out.kind, UpdateKind::Bootloader);
        assert_eq!(board.finished.clone().unwrap(), (KIND_BUNDLE, bundle));
        board.reboot();
        assert_eq!(board.bootloader_version, 3);
    }

    #[test]
    fn combined_update() {
        let ia = build_test_image(A, [2, 0, 0, 0], &payload(200_000), 0x200);
        let ib = build_test_image(B, [2, 0, 0, 0], &payload(200_000), 0x200);
        let pkg = build_test_package("2.0.0", (&ia, A), (&ib, B), Some(&build_test_bundle(3, &bootloader(2000))));
        let client = || OtaClient::new(FirmwareSource::from_bytes(pkg.clone()).unwrap(), UpdateKind::Combined, OtaConfig::default());
        let mut board = FakeOtaBoard::default();
        let out = run(&mut client(), &mut board).unwrap();
        assert_eq!((out.kind, out.bootloader_version), (UpdateKind::Combined, Some(3)));
        board.reboot();
        assert_eq!((board.active_slot, board.bootloader_version), (1, 3));
        assert_eq!(format_packed_version(board.active_app_version), "2.0.0.0");

        // Again: the bootloader is current, so only the application goes, to the other slot.
        let out = run(&mut client(), &mut board).unwrap();
        assert_eq!((out.kind, out.image_slot_base), (UpdateKind::Application, Some(A)));

        let mut old = FakeOtaBoard { old_firmware: true, ..Default::default() };
        let out = run(&mut client(), &mut old).unwrap();
        assert_eq!(out.kind, UpdateKind::Application);
    }

    /// A bootloader that runs from RAM only goes to boards with a first stage.
    #[test]
    fn the_bootloader_goes_only_where_it_runs() {
        let ia = build_test_image(A, [2, 0, 0, 0], &payload(20_000), 0x200);
        let ib = build_test_image(B, [2, 0, 0, 0], &payload(20_000), 0x200);
        let bundle = |version, reset: u32| {
            let mut bootloader = payload(2000);
            bootloader[4..8].copy_from_slice(&reset.to_le_bytes());
            build_test_bundle(version, &bootloader)
        };
        for (reset, copies, kind) in [
            (0x2400_0301, 0, UpdateKind::Application),
            (0x2400_0301, 1, UpdateKind::Combined),
            (0x0800_0301, 0, UpdateKind::Combined),
            (0x0800_0301, 2, UpdateKind::Application),
        ] {
            let pkg = build_test_package("2.0.0", (&ia, A), (&ib, B), Some(&bundle(5, reset)));
            let source = FirmwareSource::from_bytes(pkg).unwrap();
            assert_eq!(source.default_kind(), UpdateKind::Combined);
            assert_eq!(source.kind_for(4, copies != 0), kind);
            let mut board = FakeOtaBoard { bootloader_version: 4, bootloader_copies: copies, ..Default::default() };
            let out = run(&mut OtaClient::new(source.clone(), UpdateKind::Combined, OtaConfig::default()), &mut board).unwrap();
            assert_eq!(out.kind, kind);
            let mut board = FakeOtaBoard { bootloader_version: 4, bootloader_copies: copies, ..Default::default() };
            let alone = run(&mut OtaClient::new(source, UpdateKind::Bootloader, OtaConfig::default()), &mut board);
            assert_eq!(alone.is_ok(), kind == UpdateKind::Combined, "{alone:?}");
        }
    }

    #[test]
    fn board_rejection_is_reported() {
        let bundle = build_test_bundle(2, &bootloader(200)); // not newer than running (2)
        let mut board = FakeOtaBoard::default();
        let mut c = OtaClient::new(FirmwareSource::from_bytes(bundle).unwrap(), UpdateKind::Bootloader, OtaConfig::default());
        let err = run(&mut c, &mut board).unwrap_err();
        assert!(err.contains("already installed"), "{err}");
    }
}
