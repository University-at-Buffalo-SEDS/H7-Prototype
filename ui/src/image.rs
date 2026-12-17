//! LaunchCore image / bundle parsing and `.seds` firmware packages.
//!
//! Layouts follow `SEDSLauchCore/bootloader/include/launchcore/image.h`
//! (`launchcore_image_header_t`, 164 bytes packed) and `bundle.h`
//! (`launchcore_bundle_header_t`, 172 bytes packed). Every artifact is
//! validated client-side (magic, version, sizes, header CRC, payload CRC32 and
//! SHA-256) before any byte is sent to the board.

use anyhow::{Context, Result, anyhow, bail, ensure};
use sha2::{Digest, Sha256};
use std::io::Read;
use std::path::Path;

use crate::codec::{format_packed_version, pack_version};

pub const IMAGE_MAGIC: u32 = 0x4C43_494D; // "MICL" LE -> 'LCIM'
pub const IMAGE_HEADER_VERSION: u16 = 1;
pub const IMAGE_HEADER_STRUCT_SIZE: usize = 164;
pub const BUNDLE_MAGIC: u32 = 0x4C43_424E;
pub const BUNDLE_VERSION: u16 = 1;
pub const BUNDLE_HEADER_SIZE: usize = 172;
/// Ed25519 (LaunchCore 3.0). A bundle's signature size is this, or 0 for an
/// unsigned bundle that only a no-sign (bench) bootloader accepts.
pub const BOOTLOADER_SIGNATURE_SIZE: u32 = 64;

pub mod image_flags {
    pub const XIP: u32 = 1 << 0;
    pub const COPY_RAM: u32 = 1 << 1;
    pub const SIGNED: u32 = 1 << 2;
    pub const BOOTLOADER: u32 = 1 << 3;
    pub const APPLICATION: u32 = 1 << 4;
    /// Packaged unsigned on purpose (mkimage.py --no-sign): no-sign bootloaders only.
    pub const NOSIGN: u32 = 1 << 5;
}

fn le16(b: &[u8], o: usize) -> u16 {
    u16::from_le_bytes([b[o], b[o + 1]])
}
fn le32(b: &[u8], o: usize) -> u32 {
    u32::from_le_bytes(b[o..o + 4].try_into().unwrap())
}

pub fn sha256(data: &[u8]) -> [u8; 32] {
    Sha256::digest(data).into()
}

pub fn hex(data: &[u8]) -> String {
    data.iter().map(|b| format!("{b:02x}")).collect()
}

/// Parsed `launchcore_image_header_t`.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ImageHeader {
    pub header_version: u16,
    pub header_size: u16,
    pub image_size: u32,
    pub image_crc32: u32,
    pub image_sha256: [u8; 32],
    pub version: [u32; 4],
    pub image_flags: u32,
    pub slot_base_addr: u32,
    pub vector_table_addr: u32,
    pub load_addr: u32,
    pub entry_addr: u32,
    pub min_bootloader_version: u32,
    pub header_crc32: u32,
}

impl ImageHeader {
    pub fn packed_version(&self) -> u32 {
        pack_version(self.version[0], self.version[1], self.version[2], self.version[3])
    }
    pub fn version_string(&self) -> String {
        format!("{}.{}.{}.{}", self.version[0], self.version[1], self.version[2], self.version[3])
    }
}

/// A validated `.launchcore.img` application image (header + payload).
#[derive(Debug, Clone)]
pub struct LaunchCoreImage {
    pub header: ImageHeader,
    pub bytes: Vec<u8>,
}

impl LaunchCoreImage {
    /// Parse and fully validate an image file.
    pub fn parse(bytes: Vec<u8>) -> Result<Self> {
        ensure!(
            bytes.len() >= IMAGE_HEADER_STRUCT_SIZE,
            "image is {} bytes; smaller than the {IMAGE_HEADER_STRUCT_SIZE}-byte LaunchCore header",
            bytes.len()
        );
        let b = &bytes;
        let magic = le32(b, 0);
        if magic == BUNDLE_MAGIC {
            bail!("this is a LaunchCore bundle (.lcbundle), not an application image");
        }
        ensure!(magic == IMAGE_MAGIC, "bad image magic 0x{magic:08x} (expected 0x{IMAGE_MAGIC:08x})");
        let mut sha = [0u8; 32];
        sha.copy_from_slice(&b[16..48]);
        let header = ImageHeader {
            header_version: le16(b, 4),
            header_size: le16(b, 6),
            image_size: le32(b, 8),
            image_crc32: le32(b, 12),
            image_sha256: sha,
            version: [le32(b, 48), le32(b, 52), le32(b, 56), le32(b, 60)],
            image_flags: le32(b, 64),
            slot_base_addr: le32(b, 68),
            vector_table_addr: le32(b, 72),
            load_addr: le32(b, 76),
            entry_addr: le32(b, 80),
            min_bootloader_version: le32(b, 84),
            header_crc32: le32(b, 160),
        };
        ensure!(
            header.header_version == IMAGE_HEADER_VERSION,
            "unsupported image header version {}",
            header.header_version
        );
        ensure!(
            header.header_size as usize >= IMAGE_HEADER_STRUCT_SIZE,
            "image header_size {} < {IMAGE_HEADER_STRUCT_SIZE}",
            header.header_size
        );
        ensure!(header.image_size > 0, "image_size is 0");
        let crc = crc32fast::hash(&b[..160]);
        ensure!(
            crc == header.header_crc32,
            "image header CRC mismatch (stored 0x{:08x}, computed 0x{crc:08x})",
            header.header_crc32
        );
        ensure!(
            header.vector_table_addr == header.slot_base_addr.wrapping_add(header.header_size as u32),
            "vector table 0x{:08x} is not slot base 0x{:08x} + header size {}",
            header.vector_table_addr,
            header.slot_base_addr,
            header.header_size
        );
        ensure!(header.entry_addr & 1 == 1, "entry address 0x{:08x} is not a Thumb address", header.entry_addr);
        let start = header.header_size as usize;
        let expected_len = start + header.image_size as usize;
        ensure!(
            bytes.len() == expected_len,
            "file is {} bytes; header says header_size {} + image_size {} = {expected_len}",
            bytes.len(),
            header.header_size,
            header.image_size
        );
        let payload = &bytes[start..];
        let pcrc = crc32fast::hash(payload);
        ensure!(
            pcrc == header.image_crc32,
            "image payload CRC32 mismatch (stored 0x{:08x}, computed 0x{pcrc:08x})",
            header.image_crc32
        );
        ensure!(sha256(payload) == header.image_sha256, "image payload SHA-256 mismatch");
        Ok(Self { header, bytes })
    }

    pub fn load(path: &Path) -> Result<Self> {
        let bytes = std::fs::read(path).with_context(|| format!("reading {}", path.display()))?;
        Self::parse(bytes).with_context(|| format!("validating {}", path.display()))
    }

    pub fn describe(&self) -> String {
        format!(
            "LaunchCore image v{} for slot base 0x{:08x}, {} bytes, {}",
            self.header.version_string(),
            self.header.slot_base_addr,
            self.bytes.len(),
            if self.header.image_flags & image_flags::SIGNED != 0 {
                "signed"
            } else {
                "unsigned (no-sign bench bootloaders only)"
            }
        )
    }
}

/// Parsed `launchcore_bundle_header_t`.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct BundleHeader {
    pub total_size: u32,
    pub bootloader_offset: u32,
    pub bootloader_size: u32,
    pub bootloader_version: u32,
    pub bootloader_crc32: u32,
    pub bootloader_sha256: [u8; 32],
    pub bootloader_signature_size: u32,
    pub app_offset: u32,
    pub app_size: u32,
    pub app_sha256: [u8; 32],
    pub header_crc32: u32,
}

/// A validated `.lcbundle` with a bootloader, and an application as well when
/// it is a combined one.
#[derive(Debug, Clone)]
pub struct LaunchCoreBundle {
    pub header: BundleHeader,
    pub bytes: Vec<u8>,
}

/// Artifact alignment of mkbundle.py.
const BUNDLE_ALIGN: usize = 256;

/// The application part of a bundle whose header is plausible.
fn app_in_bundle(b: &[u8]) -> Option<Vec<u8>> {
    if b.len() < BUNDLE_HEADER_SIZE {
        return None;
    }
    let (offset, size) = (le32(b, 128) as usize, le32(b, 132) as usize);
    (size != 0).then(|| b.get(offset..offset.checked_add(size)?).map(<[u8]>::to_vec)).flatten()
}

fn range_ok(offset: u32, size: u32, header_size: u32, total: u32) -> bool {
    if size == 0 {
        offset == 0
    } else {
        offset >= header_size && offset <= total && size <= total - offset
    }
}

impl LaunchCoreBundle {
    pub fn parse(bytes: Vec<u8>) -> Result<Self> {
        ensure!(bytes.len() >= BUNDLE_HEADER_SIZE, "bundle is {} bytes; smaller than its header", bytes.len());
        let b = &bytes;
        let magic = le32(b, 0);
        if magic == IMAGE_MAGIC {
            bail!("this is an application image (.launchcore.img), not a LaunchCore bundle");
        }
        ensure!(magic == BUNDLE_MAGIC, "bad bundle magic 0x{magic:08x} (expected 0x{BUNDLE_MAGIC:08x})");
        ensure!(le16(b, 4) == BUNDLE_VERSION, "unsupported bundle version {}", le16(b, 4));
        ensure!(
            le16(b, 6) as usize == BUNDLE_HEADER_SIZE,
            "bundle header_size {} != {BUNDLE_HEADER_SIZE}",
            le16(b, 6)
        );
        let mut bl_sha = [0u8; 32];
        bl_sha.copy_from_slice(&b[28..60]);
        let mut app_sha = [0u8; 32];
        app_sha.copy_from_slice(&b[136..168]);
        let header = BundleHeader {
            total_size: le32(b, 8),
            bootloader_offset: le32(b, 12),
            bootloader_size: le32(b, 16),
            bootloader_version: le32(b, 20),
            bootloader_crc32: le32(b, 24),
            bootloader_sha256: bl_sha,
            bootloader_signature_size: le32(b, 124),
            app_offset: le32(b, 128),
            app_size: le32(b, 132),
            app_sha256: app_sha,
            header_crc32: le32(b, 168),
        };
        let crc = crc32fast::hash(&b[..168]);
        ensure!(
            crc == header.header_crc32,
            "bundle header CRC mismatch (stored 0x{:08x}, computed 0x{crc:08x})",
            header.header_crc32
        );
        ensure!(
            header.total_size as usize == bytes.len(),
            "bundle total_size {} != file size {}",
            header.total_size,
            bytes.len()
        );
        let hs = BUNDLE_HEADER_SIZE as u32;
        ensure!(
            range_ok(header.bootloader_offset, header.bootloader_size, hs, header.total_size),
            "bootloader section out of range"
        );
        ensure!(range_ok(header.app_offset, header.app_size, hs, header.total_size), "app section out of range");
        ensure!(header.bootloader_size > 0, "bundle carries no bootloader");
        ensure!(
            header.bootloader_signature_size == 0 || header.bootloader_signature_size == BOOTLOADER_SIGNATURE_SIZE,
            "bootloader signature size {} invalid (expected {BOOTLOADER_SIGNATURE_SIZE}, or 0 for an unsigned bundle)",
            header.bootloader_signature_size
        );
        let bl = &bytes[header.bootloader_offset as usize..(header.bootloader_offset + header.bootloader_size) as usize];
        let bcrc = crc32fast::hash(bl);
        ensure!(
            bcrc == header.bootloader_crc32,
            "bootloader CRC32 mismatch (stored 0x{:08x}, computed 0x{bcrc:08x})",
            header.bootloader_crc32
        );
        ensure!(sha256(bl) == header.bootloader_sha256, "bootloader SHA-256 mismatch");
        let bundle = Self { header, bytes };
        if let Some(app) = bundle.app()? {
            ensure!(app.header.image_sha256 == bundle.header.app_sha256, "application SHA-256 differs from the bundle header");
        }
        Ok(bundle)
    }

    /// The bootloader runs from RAM: it needs the first stage in sector 0 that
    /// loads it. One linked for internal flash is for boards without.
    pub fn needs_first_stage(&self) -> bool {
        let at = self.header.bootloader_offset as usize + 4;
        self.bytes.get(at..at + 4).is_some_and(|b| !(0x0800_0000..0x0820_0000).contains(&le32(b, 0)))
    }

    /// The application of a combined bundle.
    pub fn app(&self) -> Result<Option<LaunchCoreImage>> {
        app_in_bundle(&self.bytes).map(LaunchCoreImage::parse).transpose().context("application in the bundle")
    }

    /// This bundle's bootloader with `app`, or alone. The signature covers the
    /// bootloader (hash, version, size) and the application carries its own, so
    /// no key is needed to put signed parts together.
    pub fn with_app(&self, app: Option<&LaunchCoreImage>) -> Result<Self> {
        let align = |v: usize| v.next_multiple_of(BUNDLE_ALIGN);
        let end = (self.header.bootloader_offset + self.header.bootloader_size) as usize;
        let mut b = self.bytes[..end].to_vec();
        let (mut app_offset, mut app_size, mut app_sha) = (0u32, 0u32, [0u8; 32]);
        if let Some(a) = app {
            b.resize(align(end), 0);
            app_offset = b.len() as u32;
            app_size = a.bytes.len() as u32;
            app_sha = a.header.image_sha256;
            b.extend_from_slice(&a.bytes);
        }
        let total = b.len() as u32;
        b[8..12].copy_from_slice(&total.to_le_bytes());
        b[128..132].copy_from_slice(&app_offset.to_le_bytes());
        b[132..136].copy_from_slice(&app_size.to_le_bytes());
        b[136..168].copy_from_slice(&app_sha);
        let crc = crc32fast::hash(&b[..168]);
        b[168..172].copy_from_slice(&crc.to_le_bytes());
        Self::parse(b)
    }

    pub fn load(path: &Path) -> Result<Self> {
        let bytes = std::fs::read(path).with_context(|| format!("reading {}", path.display()))?;
        Self::parse(bytes).with_context(|| format!("validating {}", path.display()))
    }

    pub fn describe(&self) -> String {
        format!(
            "LaunchCore bundle: {}bootloader version {}, {} bytes, {}",
            match self.app() {
                Ok(Some(a)) => format!("app v{} for slot base 0x{:08x} and ", a.header.version_string(), a.header.slot_base_addr),
                _ => String::new(),
            },
            self.header.bootloader_version,
            self.bytes.len(),
            if self.header.bootloader_signature_size != 0 {
                "signed"
            } else {
                "unsigned (no-sign bench bootloaders only)"
            }
        )
    }
}

// ---------------------------------------------------------------------------
// .seds firmware package (LaunchCore docs/seds_package.md; .h7fw is its old name)
// ---------------------------------------------------------------------------

#[derive(Debug, Clone, serde::Deserialize)]
pub struct Manifest {
    pub format: u32,
    pub board: String,
    #[serde(default)]
    pub app_version: Option<String>,
    #[serde(default)]
    pub bootloader_version: Option<u32>,
    pub images: std::collections::BTreeMap<String, String>,
    pub slot_base: std::collections::BTreeMap<String, String>,
    #[serde(default)]
    pub bootloader_bundle: Option<String>,
    pub sha256: std::collections::BTreeMap<String, String>,
}

pub const PACKAGE_BOARD: &str = "H7-Prototype";

/// A validated `.seds` package: both slot images (and optionally a bundle).
#[derive(Debug, Clone)]
pub struct FirmwarePackage {
    pub manifest: Manifest,
    /// (slot name, image) — slot names as in the manifest ("A", "B").
    pub images: Vec<(String, LaunchCoreImage)>,
    pub bundle: Option<LaunchCoreBundle>,
}

pub fn parse_u32_any(s: &str) -> Result<u32> {
    let t = s.trim();
    let v = if let Some(h) = t.strip_prefix("0x").or_else(|| t.strip_prefix("0X")) {
        u32::from_str_radix(h, 16)
    } else {
        t.parse::<u32>()
    };
    v.map_err(|e| anyhow!("bad number {s:?}: {e}"))
}

impl FirmwarePackage {
    pub fn parse(bytes: &[u8]) -> Result<Self> {
        let mut zip = zip::ZipArchive::new(std::io::Cursor::new(bytes)).context("package is not a ZIP archive")?;
        let mut read_member = |name: &str| -> Result<Vec<u8>> {
            let mut f = zip.by_name(name).with_context(|| format!("package member {name:?} missing"))?;
            let mut v = Vec::with_capacity(f.size() as usize);
            f.read_to_end(&mut v).with_context(|| format!("reading member {name:?}"))?;
            Ok(v)
        };
        let manifest_bytes = read_member("manifest.json")?;
        let manifest: Manifest = serde_json::from_slice(&manifest_bytes).context("parsing manifest.json")?;
        ensure!(manifest.format == 1, "unsupported package format {}", manifest.format);
        ensure!(
            manifest.board == PACKAGE_BOARD,
            "package is for board {:?}, not {PACKAGE_BOARD:?}",
            manifest.board
        );
        ensure!(!manifest.images.is_empty(), "package lists no images");

        let mut verified = |name: &str| -> Result<Vec<u8>> {
            let data = read_member(name)?;
            let want = manifest
                .sha256
                .get(name)
                .ok_or_else(|| anyhow!("manifest has no sha256 for {name:?}"))?;
            let got = hex(&sha256(&data));
            ensure!(
                got.eq_ignore_ascii_case(want.trim()),
                "sha256 mismatch for {name:?}: manifest {want}, actual {got}"
            );
            Ok(data)
        };

        let mut images = Vec::new();
        for (slot, member) in &manifest.images {
            let data = verified(member)?;
            let img = LaunchCoreImage::parse(data).with_context(|| format!("image {member:?} (slot {slot})"))?;
            if let Some(base) = manifest.slot_base.get(slot) {
                let base = parse_u32_any(base)?;
                ensure!(
                    img.header.slot_base_addr == base,
                    "image {member:?} is linked for 0x{:08x} but the manifest says slot {slot} base is 0x{base:08x}",
                    img.header.slot_base_addr
                );
            }
            images.push((slot.clone(), img));
        }
        let bundle = match &manifest.bootloader_bundle {
            Some(member) => {
                let data = verified(member)?;
                Some(LaunchCoreBundle::parse(data).with_context(|| format!("bundle {member:?}"))?)
            }
            None => None,
        };
        Ok(Self { manifest, images, bundle })
    }

    pub fn load(path: &Path) -> Result<Self> {
        let bytes = std::fs::read(path).with_context(|| format!("reading {}", path.display()))?;
        Self::parse(&bytes).with_context(|| format!("validating package {}", path.display()))
    }

    pub fn image_for_base(&self, base: u32) -> Option<&LaunchCoreImage> {
        self.images.iter().map(|(_, i)| i).find(|i| i.header.slot_base_addr == base)
    }

    pub fn describe(&self) -> String {
        let mut s = format!(
            "H7 firmware package: app {}",
            self.manifest.app_version.as_deref().unwrap_or("?")
        );
        for (slot, img) in &self.images {
            s.push_str(&format!(
                ", slot {slot} @0x{:08x} v{}",
                img.header.slot_base_addr,
                img.header.version_string()
            ));
        }
        if let Some(b) = &self.bundle {
            s.push_str(&format!(", bootloader bundle v{}", b.header.bootloader_version));
        }
        s
    }
}

/// Anything the OTA client can send.
#[derive(Debug, Clone)]
pub enum FirmwareSource {
    Package(FirmwarePackage),
    Image(LaunchCoreImage),
    Bundle(LaunchCoreBundle),
}

/// What to install from a source.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum UpdateKind {
    Application,
    Bootloader,
    /// Both in one transfer: the bootloader updates itself, then starts the new application.
    Combined,
}

impl FirmwareSource {
    /// Load by extension, falling back to content sniffing.
    pub fn load(path: &Path) -> Result<Self> {
        let bytes = std::fs::read(path).with_context(|| format!("reading {}", path.display()))?;
        Self::from_bytes(bytes).with_context(|| format!("validating {}", path.display()))
    }

    pub fn from_bytes(bytes: Vec<u8>) -> Result<Self> {
        if bytes.len() >= 4 && &bytes[..4] == b"PK\x03\x04" {
            return Ok(Self::Package(FirmwarePackage::parse(&bytes)?));
        }
        if bytes.len() >= 4 {
            match le32(&bytes, 0) {
                IMAGE_MAGIC => return Ok(Self::Image(LaunchCoreImage::parse(bytes)?)),
                // An application-only bundle is just an image in a wrapper.
                BUNDLE_MAGIC if bytes.len() >= BUNDLE_HEADER_SIZE && le32(&bytes, 16) == 0 => {
                    let app = app_in_bundle(&bytes).ok_or_else(|| anyhow!("the bundle is empty or cut short"))?;
                    return Ok(Self::Image(LaunchCoreImage::parse(app)?));
                }
                BUNDLE_MAGIC => return Ok(Self::Bundle(LaunchCoreBundle::parse(bytes)?)),
                _ => {}
            }
        }
        bail!("unrecognised firmware file (expected .seds, .launchcore.img or .lcbundle)")
    }

    /// Everything in the file. `OtaClient` leaves the bootloader out when the
    /// board does not need it or cannot take it.
    pub fn default_kind(&self) -> UpdateKind {
        [UpdateKind::Combined, UpdateKind::Bootloader].into_iter().find(|k| self.offers(*k)).unwrap_or(UpdateKind::Application)
    }

    /// What to install on a board with this bootloader.
    pub fn kind_for(&self, bootloader_version: u32, first_stage: bool) -> UpdateKind {
        match self.default_kind() {
            UpdateKind::Combined if self.bootloader_skipped(bootloader_version, first_stage).is_some() => UpdateKind::Application,
            kind => kind,
        }
    }

    /// Why this file's bootloader does not go onto such a board, if so.
    pub fn bootloader_skipped(&self, installed: u32, first_stage: bool) -> Option<String> {
        let bundle = match self {
            Self::Package(p) => p.bundle.as_ref()?,
            Self::Bundle(b) => b,
            Self::Image(_) => return None,
        };
        let new = bundle.header.bootloader_version;
        if new <= installed {
            Some(format!("bootloader version {installed} is already installed"))
        } else if bundle.needs_first_stage() && !first_stage {
            Some(format!("bootloader version {new} needs an ST-Link once: ./build.py flash --release"))
        } else if !bundle.needs_first_stage() && first_stage {
            Some(format!("bootloader version {new} is for boards with a single bootloader"))
        } else {
            None
        }
    }

    /// Whether the file has what `kind` installs.
    pub fn offers(&self, kind: UpdateKind) -> bool {
        let (app, bootloader) = match self {
            Self::Package(p) => (true, p.bundle.is_some()),
            Self::Image(_) => (true, false),
            Self::Bundle(b) => (b.header.app_size != 0, true),
        };
        match kind {
            UpdateKind::Application => app,
            UpdateKind::Bootloader => bootloader,
            UpdateKind::Combined => app && bootloader,
        }
    }

    pub fn bootloader_version(&self) -> Option<u32> {
        match self {
            Self::Package(p) => p.bundle.as_ref().map(|b| b.header.bootloader_version),
            Self::Image(_) => None,
            Self::Bundle(b) => Some(b.header.bootloader_version),
        }
    }

    pub fn describe(&self) -> String {
        match self {
            Self::Package(p) => p.describe(),
            Self::Image(i) => i.describe(),
            Self::Bundle(b) => b.describe(),
        }
    }

    /// Select the bytes to send. For an application update the image's header
    /// `slot_base_addr` must equal the board's `target_slot_base`.
    pub fn select(&self, kind: UpdateKind, target_slot_base: u32) -> Result<SelectedImage> {
        match (kind, self) {
            (UpdateKind::Application, Self::Package(p)) => {
                let img = p.image_for_base(target_slot_base).ok_or_else(|| {
                    anyhow!(
                        "package has no image linked for the board's target slot base 0x{target_slot_base:08x} (has {})",
                        p.images
                            .iter()
                            .map(|(s, i)| format!("{s}=0x{:08x}", i.header.slot_base_addr))
                            .collect::<Vec<_>>()
                            .join(", ")
                    )
                })?;
                Ok(SelectedImage::app(img))
            }
            (UpdateKind::Application, Self::Image(img)) => {
                ensure!(
                    img.header.slot_base_addr == target_slot_base,
                    "wrong slot: this image is linked for 0x{:08x} but the board's inactive (target) slot is at 0x{target_slot_base:08x}. Send the other variant (H7-Prototype.slotA/slotB.launchcore.img) or use the .seds package.",
                    img.header.slot_base_addr
                );
                Ok(SelectedImage::app(img))
            }
            (UpdateKind::Application, Self::Bundle(b)) => match b.app()? {
                Some(img) => Self::Image(img).select(kind, target_slot_base),
                None => bail!("this .lcbundle carries only a bootloader"),
            },
            (UpdateKind::Bootloader, Self::Bundle(b)) if b.header.app_size != 0 => Ok(SelectedImage::bundle(&b.with_app(None)?)),
            (UpdateKind::Bootloader, Self::Bundle(b)) => Ok(SelectedImage::bundle(b)),
            (UpdateKind::Combined, Self::Bundle(b)) => {
                let img = b.app()?.ok_or_else(|| anyhow!("this .lcbundle carries only a bootloader"))?;
                // Checks the slot.
                Self::Image(img.clone()).select(UpdateKind::Application, target_slot_base)?;
                Ok(SelectedImage::combined(b, &img))
            }
            (UpdateKind::Combined, Self::Package(p)) => {
                let b = p.bundle.as_ref().ok_or_else(|| anyhow!("package has no bootloader_bundle"))?;
                self.select(UpdateKind::Application, target_slot_base)?;
                let img = p.image_for_base(target_slot_base).expect("selected above");
                Ok(SelectedImage::combined(&b.with_app(Some(img))?, img))
            }
            (UpdateKind::Combined, Self::Image(_)) => {
                bail!("a .launchcore.img is only an application; a combined update needs a .seds or a combined .lcbundle")
            }
            (UpdateKind::Bootloader, Self::Package(p)) => p
                .bundle
                .as_ref()
                .map(SelectedImage::bundle)
                .ok_or_else(|| anyhow!("package has no bootloader_bundle")),
            (UpdateKind::Bootloader, Self::Image(_)) => {
                bail!("a .launchcore.img is an application image; a bootloader update needs a .lcbundle")
            }
        }
    }
}

/// The exact bytes chosen for transfer plus a description.
#[derive(Debug, Clone)]
pub struct SelectedImage {
    pub kind: UpdateKind,
    pub bytes: Vec<u8>,
    pub description: String,
    /// Packed app version, or the bootloader version when only that is sent.
    pub version: u32,
    /// The bootloader version, when one is sent.
    pub bootloader_version: Option<u32>,
    pub slot_base: Option<u32>,
}

impl SelectedImage {
    fn app(img: &LaunchCoreImage) -> Self {
        Self {
            kind: UpdateKind::Application,
            bytes: img.bytes.clone(),
            description: img.describe(),
            version: img.header.packed_version(),
            bootloader_version: None,
            slot_base: Some(img.header.slot_base_addr),
        }
    }
    fn bundle(b: &LaunchCoreBundle) -> Self {
        Self {
            kind: UpdateKind::Bootloader,
            bytes: b.bytes.clone(),
            description: b.describe(),
            version: b.header.bootloader_version,
            bootloader_version: Some(b.header.bootloader_version),
            slot_base: None,
        }
    }
    fn combined(b: &LaunchCoreBundle, img: &LaunchCoreImage) -> Self {
        Self { kind: UpdateKind::Combined, bytes: b.bytes.clone(), description: b.describe(), bootloader_version: Some(b.header.bootloader_version), ..Self::app(img) }
    }
    pub fn version_string(&self) -> String {
        match self.kind {
            UpdateKind::Application | UpdateKind::Combined => format_packed_version(self.version),
            UpdateKind::Bootloader => self.version.to_string(),
        }
    }
}

// ---------------------------------------------------------------------------
// Builders (used by tests and the fake board)
// ---------------------------------------------------------------------------

/// Build a valid LaunchCore image the same way `mkimage.py` does.
pub fn build_test_image(slot_base: u32, version: [u32; 4], payload: &[u8], header_size: u16) -> Vec<u8> {
    let mut h = Vec::with_capacity(header_size as usize);
    h.extend(IMAGE_MAGIC.to_le_bytes());
    h.extend(IMAGE_HEADER_VERSION.to_le_bytes());
    h.extend(header_size.to_le_bytes());
    h.extend((payload.len() as u32).to_le_bytes());
    h.extend(crc32fast::hash(payload).to_le_bytes());
    h.extend(sha256(payload));
    for v in version {
        h.extend(v.to_le_bytes());
    }
    h.extend((image_flags::XIP | image_flags::APPLICATION).to_le_bytes());
    h.extend(slot_base.to_le_bytes());
    let vt = slot_base + header_size as u32;
    h.extend(vt.to_le_bytes()); // vector table
    h.extend(vt.to_le_bytes()); // load addr
    h.extend((vt + 0x101).to_le_bytes()); // entry (thumb)
    h.extend(1u32.to_le_bytes()); // min bootloader
    h.extend([0u8; 8]);
    h.extend([0u8; 64]);
    assert_eq!(h.len(), 160);
    let crc = crc32fast::hash(&h);
    h.extend(crc.to_le_bytes());
    h.resize(header_size as usize, 0);
    h.extend_from_slice(payload);
    h
}

/// Build a valid bootloader-only bundle the same way `mkbundle.py` does.
pub fn build_test_bundle(bootloader_version: u32, bootloader: &[u8]) -> Vec<u8> {
    let align = |v: usize| (v + 31) & !31;
    let bl_off = align(BUNDLE_HEADER_SIZE);
    let total = bl_off + bootloader.len();
    let mut h = Vec::new();
    h.extend(BUNDLE_MAGIC.to_le_bytes());
    h.extend(BUNDLE_VERSION.to_le_bytes());
    h.extend((BUNDLE_HEADER_SIZE as u16).to_le_bytes());
    h.extend((total as u32).to_le_bytes());
    h.extend((bl_off as u32).to_le_bytes());
    h.extend((bootloader.len() as u32).to_le_bytes());
    h.extend(bootloader_version.to_le_bytes());
    h.extend(crc32fast::hash(bootloader).to_le_bytes());
    h.extend(sha256(bootloader));
    h.extend([0x5Au8; 64]);
    h.extend(BOOTLOADER_SIGNATURE_SIZE.to_le_bytes());
    h.extend(0u32.to_le_bytes());
    h.extend(0u32.to_le_bytes());
    h.extend([0u8; 32]);
    assert_eq!(h.len(), 168);
    let crc = crc32fast::hash(&h);
    h.extend(crc.to_le_bytes());
    h.resize(bl_off, 0);
    h.extend_from_slice(bootloader);
    h
}

/// Build a `.seds` package (ZIP) from members, computing sha256 entries.
pub fn build_test_package(
    app_version: &str,
    slot_a: (&[u8], u32),
    slot_b: (&[u8], u32),
    bundle: Option<&[u8]>,
) -> Vec<u8> {
    use std::io::Write;
    let mut sha = serde_json::Map::new();
    sha.insert("slotA.launchcore.img".into(), hex(&sha256(slot_a.0)).into());
    sha.insert("slotB.launchcore.img".into(), hex(&sha256(slot_b.0)).into());
    let mut manifest = serde_json::json!({
        "format": 1,
        "board": PACKAGE_BOARD,
        "app_version": app_version,
        "bootloader_version": 2,
        "images": {"A": "slotA.launchcore.img", "B": "slotB.launchcore.img"},
        "slot_base": {"A": format!("0x{:08X}", slot_a.1), "B": format!("0x{:08X}", slot_b.1)},
    });
    if let Some(b) = bundle {
        sha.insert("bootloader.lcbundle".into(), hex(&sha256(b)).into());
        manifest["bootloader_bundle"] = "bootloader.lcbundle".into();
    }
    manifest["sha256"] = serde_json::Value::Object(sha);
    let mut buf = std::io::Cursor::new(Vec::new());
    {
        let mut z = zip::ZipWriter::new(&mut buf);
        let opts = zip::write::SimpleFileOptions::default().compression_method(zip::CompressionMethod::Deflated);
        z.start_file("manifest.json", opts).unwrap();
        z.write_all(serde_json::to_string_pretty(&manifest).unwrap().as_bytes()).unwrap();
        z.start_file("slotA.launchcore.img", opts).unwrap();
        z.write_all(slot_a.0).unwrap();
        z.start_file("slotB.launchcore.img", opts).unwrap();
        z.write_all(slot_b.0).unwrap();
        if let Some(b) = bundle {
            z.start_file("bootloader.lcbundle", opts).unwrap();
            z.write_all(b).unwrap();
        }
        z.finish().unwrap();
    }
    buf.into_inner()
}

#[cfg(test)]
mod tests {
    use super::*;

    const A: u32 = 0x9004_0000;
    const B: u32 = 0x9104_0000;

    fn payload(n: usize) -> Vec<u8> {
        (0..n).map(|i| (i * 7 + 3) as u8).collect()
    }

    #[test]
    fn image_roundtrip_and_validation() {
        let img = build_test_image(A, [1, 2, 3, 4], &payload(1000), 0x200);
        let parsed = LaunchCoreImage::parse(img.clone()).unwrap();
        assert_eq!(parsed.header.slot_base_addr, A);
        assert_eq!(parsed.header.header_size, 0x200);
        assert_eq!(parsed.header.image_size, 1000);
        assert_eq!(format_packed_version(parsed.header.packed_version()), "1.2.3.4");

        let mut bad = img.clone();
        bad[0x200 + 10] ^= 1;
        assert!(format!("{:#}", LaunchCoreImage::parse(bad).unwrap_err()).contains("CRC32"));
        let mut bad = img.clone();
        bad[70] ^= 1; // slot base byte -> header CRC
        assert!(format!("{:#}", LaunchCoreImage::parse(bad).unwrap_err()).contains("header CRC"));
        let mut bad = img.clone();
        bad.pop();
        assert!(LaunchCoreImage::parse(bad).is_err());
        let mut bad = img;
        bad[0] = 0;
        assert!(format!("{:#}", LaunchCoreImage::parse(bad).unwrap_err()).contains("magic"));
    }

    #[test]
    fn bundle_validation() {
        let b = build_test_bundle(3, &payload(777));
        let parsed = LaunchCoreBundle::parse(b.clone()).unwrap();
        assert_eq!(parsed.header.bootloader_version, 3);
        assert_eq!(parsed.header.bootloader_offset, 192);
        let mut bad = b.clone();
        let n = bad.len();
        bad[n - 1] ^= 1;
        assert!(format!("{:#}", LaunchCoreBundle::parse(bad).unwrap_err()).contains("CRC32"));
        let mut bad = b;
        bad.push(0);
        assert!(LaunchCoreBundle::parse(bad).is_err());
        assert!(LaunchCoreBundle::parse(build_test_image(A, [1, 0, 0, 0], &payload(64), 0x200)).is_err());
    }

    /// Rewrites a test bundle's signature size field (offset 124) and header CRC.
    fn with_signature_size(mut b: Vec<u8>, size: u32) -> Vec<u8> {
        b[124..128].copy_from_slice(&size.to_le_bytes());
        let crc = crc32fast::hash(&b[..168]);
        b[168..172].copy_from_slice(&crc.to_le_bytes());
        b
    }

    #[test]
    fn bundle_signature_sizes() {
        let b = build_test_bundle(3, &payload(256));
        assert!(LaunchCoreBundle::parse(b.clone()).unwrap().describe().ends_with("signed"));
        let unsigned = LaunchCoreBundle::parse(with_signature_size(b.clone(), 0)).unwrap();
        assert!(unsigned.describe().contains("unsigned"));
        // A 2.x HMAC bundle (32-byte signature) is refused.
        let err = LaunchCoreBundle::parse(with_signature_size(b, 32)).unwrap_err();
        assert!(format!("{err:#}").contains("signature size 32"));
    }

    #[test]
    fn package_selects_by_target_slot() {
        let ia = build_test_image(A, [1, 2, 3, 0], &payload(500), 0x200);
        let ib = build_test_image(B, [1, 2, 3, 0], &payload(500), 0x200);
        let bundle = build_test_bundle(5, &payload(300));
        let pkg = build_test_package("1.2.3", (&ia, A), (&ib, B), Some(&bundle));
        let src = FirmwareSource::from_bytes(pkg).unwrap();
        let FirmwareSource::Package(p) = &src else { panic!() };
        assert_eq!(p.images.len(), 2);
        assert_eq!(src.select(UpdateKind::Application, B).unwrap().bytes, ib);
        assert_eq!(src.select(UpdateKind::Application, A).unwrap().bytes, ia);
        assert!(src.select(UpdateKind::Application, 0x9200_0000).is_err());
        assert_eq!(src.select(UpdateKind::Bootloader, 0).unwrap().bytes, bundle);
    }

    #[test]
    fn combined_bundles() {
        let ia = build_test_image(A, [1, 2, 3, 0], &payload(500), 0x200);
        let ib = build_test_image(B, [1, 2, 3, 0], &payload(500), 0x200);
        let bundle = build_test_bundle(5, &payload(300));
        let src = FirmwareSource::from_bytes(build_test_package("1.2.3", (&ia, A), (&ib, B), Some(&bundle))).unwrap();
        assert!(src.offers(UpdateKind::Combined));
        let sent = src.select(UpdateKind::Combined, B).unwrap();
        assert_eq!((sent.slot_base, sent.bootloader_version), (Some(B), Some(5)));
        assert!(src.select(UpdateKind::Combined, 0x9200_0000).is_err());

        // The same file, opened on its own, offers all three.
        let one = FirmwareSource::from_bytes(sent.bytes.clone()).unwrap();
        assert_eq!(one.default_kind(), UpdateKind::Combined);
        assert_eq!(one.select(UpdateKind::Combined, B).unwrap().bytes, sent.bytes);
        assert_eq!(one.select(UpdateKind::Application, B).unwrap().bytes, ib);
        assert_eq!(one.select(UpdateKind::Bootloader, B).unwrap().bytes, bundle);
        assert!(one.select(UpdateKind::Combined, A).unwrap_err().to_string().contains("wrong slot"));

        let mut bad = sent.bytes;
        let n = bad.len();
        bad[n - 1] ^= 1;
        assert!(FirmwareSource::from_bytes(bad).is_err());
        assert!(!FirmwareSource::from_bytes(ia).unwrap().offers(UpdateKind::Combined));
        let only_boot = FirmwareSource::from_bytes(bundle).unwrap();
        assert!(!only_boot.offers(UpdateKind::Combined) && !only_boot.offers(UpdateKind::Application));
    }

    #[test]
    fn package_sha_mismatch_rejected() {
        let ia = build_test_image(A, [1, 0, 0, 0], &payload(100), 0x200);
        let ib = build_test_image(B, [1, 0, 0, 0], &payload(100), 0x200);
        // Swap members so the manifest slot base check fails.
        let pkg = build_test_package("1.0.0", (&ib, A), (&ia, B), None);
        assert!(format!("{:#}", FirmwarePackage::parse(&pkg).unwrap_err()).contains("linked for"));
        // Tamper with a hash inside the zip by rebuilding with wrong data.
        let good = build_test_package("1.0.0", (&ia, A), (&ib, B), None);
        let mut z = zip::ZipArchive::new(std::io::Cursor::new(&good)).unwrap();
        let mut manifest = String::new();
        z.by_name("manifest.json").unwrap().read_to_string(&mut manifest).unwrap();
        let tampered = manifest.replacen(&hex(&sha256(&ia))[..8], "00000000", 1);
        use std::io::Write;
        let mut buf = std::io::Cursor::new(Vec::new());
        {
            let mut w = zip::ZipWriter::new(&mut buf);
            let o = zip::write::SimpleFileOptions::default();
            w.start_file("manifest.json", o).unwrap();
            w.write_all(tampered.as_bytes()).unwrap();
            w.start_file("slotA.launchcore.img", o).unwrap();
            w.write_all(&ia).unwrap();
            w.start_file("slotB.launchcore.img", o).unwrap();
            w.write_all(&ib).unwrap();
            w.finish().unwrap();
        }
        let err = format!("{:#}", FirmwarePackage::parse(&buf.into_inner()).unwrap_err());
        assert!(err.contains("sha256 mismatch"), "{err}");
    }

    #[test]
    fn raw_image_wrong_slot_is_clear_error() {
        let ia = build_test_image(A, [1, 0, 0, 0], &payload(100), 0x200);
        let src = FirmwareSource::from_bytes(ia).unwrap();
        let err = format!("{:#}", src.select(UpdateKind::Application, B).unwrap_err());
        assert!(err.contains("wrong slot"), "{err}");
        assert!(src.select(UpdateKind::Application, A).is_ok());
        assert!(src.select(UpdateKind::Bootloader, A).is_err());
    }
}
