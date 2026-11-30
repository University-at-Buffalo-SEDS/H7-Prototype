//! USB CDC link envelope (docs/protocol.md section 1).
//!
//! ```text
//! +------+------+--------+--------+------------------------+
//! | 0xA5 | 0x5A | len_lo | len_hi | SEDSnet packed frame   |
//! +------+------+--------+--------+------------------------+
//! ```
//!
//! `A7 7A` uses the same header and carries an ASCII log line. A SEDSnet frame
//! ends with a little-endian CRC32 (IEEE) of the preceding bytes; the deframer
//! only accepts an `A5 5A` candidate whose CRC matches and otherwise rescans
//! forward one byte past the rejected magic.

/// Magic for a SEDSnet frame.
pub const MAGIC_FRAME: [u8; 2] = [0xA5, 0x5A];
/// Magic for an ASCII log record.
pub const MAGIC_LOG: [u8; 2] = [0xA7, 0x7A];
/// Envelope header length (magic + LE16 length).
pub const HEADER_LEN: usize = 4;
/// Largest payload allowed by the envelope.
pub const MAX_PAYLOAD: usize = 2048;
/// A SEDSnet frame needs at least one byte plus its 4-byte CRC.
pub const MIN_SEDSNET_FRAME: usize = 5;

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum LinkFrame {
    /// A CRC-verified SEDSnet packed frame (CRC included).
    Sedsnet(Vec<u8>),
    /// An ASCII log record from the firmware.
    Log(String),
}

#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct DeframerStats {
    pub frames: u64,
    pub logs: u64,
    pub crc_errors: u64,
    /// Candidates rejected for an out-of-range length or non-text log payload.
    pub bad_headers: u64,
    /// Bytes skipped while hunting for a valid header.
    pub discarded_bytes: u64,
    pub bytes_in: u64,
}

/// Compute the CRC32 (IEEE/zlib) used by SEDSnet frames.
pub fn crc32(data: &[u8]) -> u32 {
    crc32fast::hash(data)
}

/// True when the trailing LE CRC32 of `frame` matches its preceding bytes.
pub fn sedsnet_crc_ok(frame: &[u8]) -> bool {
    if frame.len() < MIN_SEDSNET_FRAME {
        return false;
    }
    let (body, tail) = frame.split_at(frame.len() - 4);
    crc32(body) == u32::from_le_bytes([tail[0], tail[1], tail[2], tail[3]])
}

/// Wrap a SEDSnet frame in the `A5 5A` envelope.
pub fn encode_frame(payload: &[u8]) -> Result<Vec<u8>, FramingError> {
    encode_with_magic(MAGIC_FRAME, payload)
}

/// Wrap an ASCII log record in the `A7 7A` envelope (used by tests / fake board).
pub fn encode_log(text: &str) -> Result<Vec<u8>, FramingError> {
    encode_with_magic(MAGIC_LOG, text.as_bytes())
}

fn encode_with_magic(magic: [u8; 2], payload: &[u8]) -> Result<Vec<u8>, FramingError> {
    if payload.is_empty() || payload.len() > MAX_PAYLOAD {
        return Err(FramingError::BadLength(payload.len()));
    }
    let mut out = Vec::with_capacity(HEADER_LEN + payload.len());
    out.extend_from_slice(&magic);
    out.extend_from_slice(&(payload.len() as u16).to_le_bytes());
    out.extend_from_slice(payload);
    Ok(out)
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum FramingError {
    BadLength(usize),
}

impl std::fmt::Display for FramingError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            FramingError::BadLength(n) => write!(f, "payload length {n} outside 1..={MAX_PAYLOAD}"),
        }
    }
}
impl std::error::Error for FramingError {}

fn is_log_text(bytes: &[u8]) -> bool {
    bytes
        .iter()
        .all(|&b| b == b'\n' || b == b'\r' || b == b'\t' || (0x20..0x7F).contains(&b))
}

/// Streaming deframer with CRC-based resynchronisation.
#[derive(Debug, Default)]
pub struct Deframer {
    buf: Vec<u8>,
    stats: DeframerStats,
}

impl Deframer {
    pub fn new() -> Self {
        Self::default()
    }

    pub fn stats(&self) -> DeframerStats {
        self.stats
    }

    /// Bytes held waiting for the rest of a candidate frame.
    pub fn pending(&self) -> usize {
        self.buf.len()
    }

    pub fn reset(&mut self) {
        self.buf.clear();
    }

    /// Feed raw bytes; returns every complete frame found.
    pub fn push(&mut self, data: &[u8]) -> Vec<LinkFrame> {
        self.stats.bytes_in += data.len() as u64;
        self.buf.extend_from_slice(data);
        let mut out = Vec::new();
        let mut pos = 0usize;
        loop {
            // Hunt for a magic.
            let Some(start) = find_magic(&self.buf[pos..]).map(|i| pos + i) else {
                // Keep a trailing 0xA5/0xA7 that might start a magic.
                let keep_from = match self.buf.last() {
                    Some(&0xA5) | Some(&0xA7) if self.buf.len() > pos => self.buf.len() - 1,
                    _ => self.buf.len(),
                };
                self.stats.discarded_bytes += (keep_from - pos) as u64;
                pos = keep_from;
                break;
            };
            self.stats.discarded_bytes += (start - pos) as u64;
            pos = start;
            if self.buf.len() - pos < HEADER_LEN {
                break; // need more header bytes
            }
            let is_log = self.buf[pos] == MAGIC_LOG[0];
            let len = u16::from_le_bytes([self.buf[pos + 2], self.buf[pos + 3]]) as usize;
            let min = if is_log { 1 } else { MIN_SEDSNET_FRAME };
            if len < min || len > MAX_PAYLOAD {
                self.stats.bad_headers += 1;
                self.stats.discarded_bytes += 1;
                pos += 1;
                continue;
            }
            if self.buf.len() - pos < HEADER_LEN + len {
                break; // wait for the payload
            }
            let payload = &self.buf[pos + HEADER_LEN..pos + HEADER_LEN + len];
            if is_log {
                if is_log_text(payload) {
                    self.stats.logs += 1;
                    out.push(LinkFrame::Log(String::from_utf8_lossy(payload).into_owned()));
                    pos += HEADER_LEN + len;
                } else {
                    self.stats.bad_headers += 1;
                    self.stats.discarded_bytes += 1;
                    pos += 1;
                }
            } else if sedsnet_crc_ok(payload) {
                self.stats.frames += 1;
                out.push(LinkFrame::Sedsnet(payload.to_vec()));
                pos += HEADER_LEN + len;
            } else {
                self.stats.crc_errors += 1;
                self.stats.discarded_bytes += 1;
                pos += 1;
            }
        }
        self.buf.drain(..pos);
        out
    }
}

fn find_magic(data: &[u8]) -> Option<usize> {
    data.windows(2)
        .position(|w| w == MAGIC_FRAME || w == MAGIC_LOG)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn seds_frame(body: &[u8]) -> Vec<u8> {
        let mut f = body.to_vec();
        f.extend_from_slice(&crc32(body).to_le_bytes());
        f
    }

    #[test]
    fn crc_reference_value() {
        assert_eq!(crc32(b"123456789"), 0xCBF4_3926);
    }

    #[test]
    fn encode_layout() {
        let f = seds_frame(b"hello");
        let e = encode_frame(&f).unwrap();
        assert_eq!(&e[..4], &[0xA5, 0x5A, 9, 0]);
        assert_eq!(&e[4..], &f[..]);
        assert!(encode_frame(&[]).is_err());
        assert!(encode_frame(&vec![0; 2049]).is_err());
        assert!(encode_frame(&vec![0; 2048]).is_ok());
    }

    #[test]
    fn decodes_back_to_back_frames_and_logs() {
        let a = seds_frame(b"alpha");
        let b = seds_frame(&[0xA5, 0x5A, 0xA5, 0x5A, 1, 2, 3]);
        let mut wire = encode_frame(&a).unwrap();
        wire.extend(encode_log("boot ok\r\n").unwrap());
        wire.extend(encode_frame(&b).unwrap());
        let mut d = Deframer::new();
        let out = d.push(&wire);
        assert_eq!(
            out,
            vec![
                LinkFrame::Sedsnet(a),
                LinkFrame::Log("boot ok\r\n".into()),
                LinkFrame::Sedsnet(b)
            ]
        );
        assert_eq!(d.pending(), 0);
        assert_eq!(d.stats().crc_errors, 0);
    }

    #[test]
    fn byte_at_a_time() {
        let a = seds_frame(&(0..200u8).collect::<Vec<_>>());
        let wire = encode_frame(&a).unwrap();
        let mut d = Deframer::new();
        let mut got = Vec::new();
        for b in &wire {
            got.extend(d.push(&[*b]));
        }
        assert_eq!(got, vec![LinkFrame::Sedsnet(a)]);
    }

    #[test]
    fn resyncs_after_garbage_and_corruption() {
        let a = seds_frame(b"first frame");
        let b = seds_frame(b"second frame");
        let mut corrupted = encode_frame(&a).unwrap();
        let n = corrupted.len();
        corrupted[n - 6] ^= 0xFF; // break CRC
        let mut wire = vec![0x00, 0xA5, 0x13, 0xA5]; // noise incl. a lone A5
        wire.extend(corrupted);
        wire.extend([0xA5, 0x5A, 0xFF, 0x7F]); // bogus length header
        wire.extend(encode_frame(&b).unwrap());
        let mut d = Deframer::new();
        let out = d.push(&wire);
        assert_eq!(out, vec![LinkFrame::Sedsnet(b)]);
        assert_eq!(d.stats().crc_errors, 1);
        assert!(d.stats().bad_headers >= 1);
    }

    #[test]
    fn false_sync_with_long_length_does_not_lose_following_frame() {
        // A fake header announcing 300 bytes swallows the real frame until the CRC
        // check fails; the deframer must then rescan the buffered bytes.
        let real = seds_frame(b"real data");
        let mut wire = vec![0xA5, 0x5A, 0x2C, 0x01];
        wire.extend(encode_frame(&real).unwrap());
        wire.extend(vec![0u8; 300]);
        let mut d = Deframer::new();
        let out = d.push(&wire);
        assert_eq!(out, vec![LinkFrame::Sedsnet(real)]);
        assert_eq!(d.stats().crc_errors, 1);
    }

    #[test]
    fn frame_split_across_pushes_after_noise() {
        let a = seds_frame(b"split me please");
        let mut wire = vec![1, 2, 3];
        wire.extend(encode_frame(&a).unwrap());
        let (x, y) = wire.split_at(7);
        let mut d = Deframer::new();
        assert!(d.push(x).is_empty());
        assert_eq!(d.push(y), vec![LinkFrame::Sedsnet(a)]);
        assert_eq!(d.stats().discarded_bytes, 3);
    }

    #[test]
    fn binary_log_payload_is_rejected() {
        let mut wire = vec![0xA7, 0x7A, 3, 0, 0x00, 0xFF, 0x01];
        let a = seds_frame(b"after");
        wire.extend(encode_frame(&a).unwrap());
        let mut d = Deframer::new();
        assert_eq!(d.push(&wire), vec![LinkFrame::Sedsnet(a)]);
    }
}
