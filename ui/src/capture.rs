//! H7_ADC_BLOCK gap detection and local recording (CSV and raw .bin).
//!
//! Raw `.bin` format: a sequence of records `u16 len (LE)` + the exact
//! H7_ADC_BLOCK payload (`len` bytes), as received.
//!
//! CSV columns: `capture_id,frame_index,time_s,ch1_code..ch4_code,ch1_v..ch4_v`
//! (cells empty for channels not in the block's mask). Volts use the board
//! configuration's gain/offset known at recording time.

use crate::codec::{AdcBlock, H7Config, code_to_volts};
use anyhow::{Context, Result};
use std::fs::File;
use std::io::{BufWriter, Write};
use std::path::{Path, PathBuf};

#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct GapReport {
    /// Frames missing before this block (0 = contiguous).
    pub missing_frames: u64,
    /// The block started a new capture (id changed or index went backwards).
    pub new_capture: bool,
}

#[derive(Debug, Clone, Default)]
pub struct GapTracker {
    capture_id: Option<u32>,
    next_index: u64,
    pub blocks: u64,
    pub frames: u64,
    pub gaps: u64,
    pub missing_frames: u64,
}

impl GapTracker {
    pub fn reset(&mut self) {
        *self = Self::default();
    }

    pub fn observe(&mut self, b: &AdcBlock) -> GapReport {
        let first = b.first_frame_index as u64;
        let mut rep = GapReport::default();
        if self.capture_id != Some(b.capture_id) || first < self.next_index {
            if self.capture_id.is_some() {
                rep.new_capture = true;
            }
            // A first block seen mid-capture (first > 0) is not counted as a gap.
            self.capture_id = Some(b.capture_id);
            self.blocks = 0;
            self.frames = 0;
            self.gaps = 0;
            self.missing_frames = 0;
        } else if first > self.next_index {
            rep.missing_frames = first - self.next_index;
            self.gaps += 1;
            self.missing_frames += rep.missing_frames;
        }
        self.next_index = first + b.frame_count as u64;
        self.blocks += 1;
        self.frames += b.frame_count as u64;
        rep
    }

    pub fn capture_id(&self) -> Option<u32> {
        self.capture_id
    }
}

pub struct Recorder {
    csv: Option<(PathBuf, BufWriter<File>)>,
    bin: Option<(PathBuf, BufWriter<File>)>,
    pub blocks: u64,
    pub frames: u64,
    pub bytes_bin: u64,
}

impl Recorder {
    pub fn start(csv: Option<&Path>, bin: Option<&Path>) -> Result<Self> {
        let csv = match csv {
            Some(p) => {
                let mut w = BufWriter::new(File::create(p).with_context(|| format!("creating {}", p.display()))?);
                writeln!(
                    w,
                    "capture_id,frame_index,time_s,ch1_code,ch2_code,ch3_code,ch4_code,ch1_v,ch2_v,ch3_v,ch4_v"
                )?;
                Some((p.to_path_buf(), w))
            }
            None => None,
        };
        let bin = match bin {
            Some(p) => Some((
                p.to_path_buf(),
                BufWriter::new(File::create(p).with_context(|| format!("creating {}", p.display()))?),
            )),
            None => None,
        };
        Ok(Self { csv, bin, blocks: 0, frames: 0, bytes_bin: 0 })
    }

    pub fn paths(&self) -> Vec<PathBuf> {
        self.csv.iter().map(|(p, _)| p.clone()).chain(self.bin.iter().map(|(p, _)| p.clone())).collect()
    }

    pub fn write_block(&mut self, block: &AdcBlock, raw: &[u8], cfg: &H7Config) -> Result<()> {
        if let Some((_, w)) = &mut self.bin {
            w.write_all(&(raw.len() as u16).to_le_bytes())?;
            w.write_all(raw)?;
            self.bytes_bin += 2 + raw.len() as u64;
        }
        if let Some((_, w)) = &mut self.csv {
            let chans = block.channel_list();
            let rate = block.sample_rate_hz.max(1) as f64;
            let mut line = String::with_capacity(96);
            for f in 0..block.frame_count as usize {
                let idx = block.first_frame_index as u64 + f as u64;
                let mut codes = [None; 4];
                for (k, &ch) in chans.iter().enumerate() {
                    codes[ch] = Some(block.code(f, k));
                }
                line.clear();
                use std::fmt::Write as _;
                let _ = write!(line, "{},{},{:.9}", block.capture_id, idx, idx as f64 / rate);
                for c in codes {
                    match c {
                        Some(c) => {
                            let _ = write!(line, ",{c}");
                        }
                        None => line.push(','),
                    }
                }
                for (ch, c) in codes.iter().enumerate() {
                    match c {
                        Some(c) => {
                            let _ = write!(line, ",{:.6}", code_to_volts(*c, cfg.gain[ch], cfg.offset_v[ch]));
                        }
                        None => line.push(','),
                    }
                }
                writeln!(w, "{line}")?;
            }
        }
        self.blocks += 1;
        self.frames += block.frame_count as u64;
        Ok(())
    }

    pub fn finish(mut self) -> Result<()> {
        if let Some((_, w)) = &mut self.csv {
            w.flush()?;
        }
        if let Some((_, w)) = &mut self.bin {
            w.flush()?;
        }
        Ok(())
    }
}

/// Read back a raw `.bin` recording.
pub fn read_bin(path: &Path) -> Result<Vec<AdcBlock>> {
    let data = std::fs::read(path)?;
    let mut out = Vec::new();
    let mut i = 0;
    while i + 2 <= data.len() {
        let n = u16::from_le_bytes([data[i], data[i + 1]]) as usize;
        i += 2;
        anyhow::ensure!(i + n <= data.len(), "truncated record at {i}");
        out.push(AdcBlock::decode(&data[i..i + n]).map_err(|e| anyhow::anyhow!("{e}"))?);
        i += n;
    }
    Ok(out)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn blk(id: u32, first: u32, frames: u16) -> AdcBlock {
        AdcBlock {
            channel_mask: 0b0011,
            frame_count: frames,
            first_frame_index: first,
            sample_rate_hz: 1000,
            capture_id: id,
            codes: (0..frames as u32 * 2).map(|v| v as u16).collect(),
        }
    }

    #[test]
    fn detects_gaps_and_new_captures() {
        let mut g = GapTracker::default();
        assert_eq!(g.observe(&blk(1, 0, 10)), GapReport::default());
        assert_eq!(g.observe(&blk(1, 10, 10)).missing_frames, 0);
        assert_eq!(g.observe(&blk(1, 25, 10)).missing_frames, 5);
        assert_eq!((g.gaps, g.missing_frames, g.frames), (1, 5, 30));
        let r = g.observe(&blk(2, 0, 10));
        assert!(r.new_capture);
        assert_eq!((g.gaps, g.frames), (0, 10));
    }

    #[test]
    fn records_csv_and_bin() {
        let dir = std::env::temp_dir().join(format!("h7ui-rec-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let csv = dir.join("a.csv");
        let bin = dir.join("a.bin");
        let mut r = Recorder::start(Some(&csv), Some(&bin)).unwrap();
        let b = blk(7, 100, 3);
        r.write_block(&b, &b.encode(), &H7Config::default()).unwrap();
        r.finish().unwrap();
        let text = std::fs::read_to_string(&csv).unwrap();
        let lines: Vec<_> = text.lines().collect();
        assert_eq!(lines.len(), 4);
        assert!(lines[1].starts_with("7,100,0.100000000,0,1,,,"), "{}", lines[1]);
        assert_eq!(read_bin(&bin).unwrap(), vec![b]);
        let _ = std::fs::remove_dir_all(dir);
    }
}
