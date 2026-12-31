#![doc = include_str!("../README.md")]
//!
//! # How it works
//!
//! - The numbers in the comments are sections of `docs/PROTOCOL.md` of ESPIQ.
//! - A command is repeated after 500 ms with the same frame (`START` of a
//!   reception: 3 s; during a transmission: 150 ms).
//! - An I/O thread carries the frames of a running stream; commands go
//!   through it. Snapshots need no thread.
//! - RX: the 24-bit index is extended; a jump of the index is a gap. TX: the
//!   driver never sends at or above the credit of the device and never has
//!   more than 250 ms of samples in it.

mod caps;
mod connection;
mod device;
mod error;
#[cfg(test)]
#[allow(clippy::unwrap_used, clippy::indexing_slicing)]
mod fake;
mod rx;
mod sweep;
pub mod transport;
mod tx;
mod tx_loop;
mod types;
mod wire;

pub use caps::{Capabilities, Change, Gain, Profile, Settings};
pub use connection::LogLine;
pub use device::{Device, DeviceInfo, Snapshot};
pub use error::{Error, Result};
pub use rx::{Block, Marks, RxStream};
pub use sweep::{Sweep, SweepConfig};
pub use transport::ports;
pub use tx::{TxEvent, TxStream};
pub use tx_loop::TxLoop;
pub use types::{Direction, Format, Rate, ci10_to_ci16, ci16_to_ci10};
