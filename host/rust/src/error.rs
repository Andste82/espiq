//! The error type of the driver.

/// An error of the driver.
#[derive(Debug, Clone, PartialEq, Eq)]
#[non_exhaustive]
pub enum Error {
    /// A value the device cannot take.
    InvalidArgument(String),
    /// Not possible now, for example while a stream runs.
    InvalidState(String),
    /// The device or the platform cannot do this.
    Unsupported(String),
    /// No ESPIQ device answered.
    NotFound(String),
    /// Another program holds the port.
    Busy(String),
    /// The port could not be opened, read or written.
    Io(String),
    /// The device did not answer in time.
    Timeout(String),
    /// The device went away.
    Disconnected(String),
    /// The device reported a failure or broke the protocol.
    Device(String),
}

/// Result alias of this crate.
pub type Result<T, E = Error> = core::result::Result<T, E>;

impl core::fmt::Display for Error {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        let (what, text) = match self {
            Self::InvalidArgument(t) => ("invalid argument", t),
            Self::InvalidState(t) => ("invalid state", t),
            Self::Unsupported(t) => ("unsupported", t),
            Self::NotFound(t) => ("not found", t),
            Self::Busy(t) => ("busy", t),
            Self::Io(t) => ("i/o error", t),
            Self::Timeout(t) => ("timeout", t),
            Self::Disconnected(t) => ("disconnected", t),
            Self::Device(t) => ("device error", t),
        };
        write!(f, "{what}: {text}")
    }
}

impl core::error::Error for Error {}

/// The error of a status other than `OK` in the answer to `what`.
pub(crate) fn status_error(what: &str, status: u16) -> Error {
    use crate::wire::status;
    let text = format!("the device answered {what} with status {status}");
    match status {
        status::OUT_OF_RANGE => Error::InvalidArgument(text),
        status::STATE => Error::InvalidState(text),
        status::UNKNOWN => Error::Unsupported(text),
        _ => Error::Device(text),
    }
}
