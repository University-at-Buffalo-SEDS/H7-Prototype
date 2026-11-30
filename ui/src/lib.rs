//! H7 Prototype host library: link framing, payload codecs, firmware images,
//! OTA client, SEDSnet session and the background I/O worker used by the GUI.

pub mod capture;
pub mod codec;
pub mod display;
pub mod framing;
pub mod image;
pub mod ota;
pub mod ota_runner;
pub mod schema;
pub mod serial;
pub mod session;
pub mod worker;
