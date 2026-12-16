// SPDX-License-Identifier: BSD-2-Clause
//! Several programs on one Bluetooth adapter on Linux, with no bluetoothd and no D-Bus.
//!
//! This is the C library btshare, compiled into the crate.
//!
//! ```no_run
//! use std::time::Duration;
//! let bt = btshare::Adapter::join(btshare::Config { name: "myprogram", adapter: Some("hci0"), ..Default::default() })?;
//! let _advert = bt.advertise(btshare::Advert { name: "my-name", connectable: true, ..Default::default() })?;
//! let _scan = bt.scan(btshare::Scan { active: true, ..Default::default() }, |d| println!("{} {:?}", d.address, d.name()))?;
//! bt.run(Some(Duration::from_secs(10)), || false)?;
//! # Ok::<(), btshare::Error>(())
//! ```
//!
//! The library starts no threads. The closures that a program gives are called from
//! [`Adapter::dispatch`], and so from [`Adapter::run`]. An adapter stays on the thread that
//! joined it. An item is removed when it is dropped, and the adapter is left when it is dropped.
//! A [`GattClient`] is closed when it is dropped.
//!
//! `docs/DESIGN.md` in the repository says what the library does and why.

use std::cell::{Cell, RefCell};
use std::ffi::{c_char, c_int, c_uint, c_void, CStr, CString};
use std::fmt;
use std::marker::PhantomData;
use std::os::fd::{FromRawFd, IntoRawFd, OwnedFd, RawFd};
use std::rc::{Rc, Weak};
use std::time::{Duration, Instant};

#[doc(hidden)]
pub mod ffi;

/// A failure of the library: the errno, and the library's own words for it.
#[derive(Debug, Clone)]
pub struct Error {
    pub errno: i32,
    pub why: String,
}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(&self.why)
    }
}

impl std::error::Error for Error {}

impl Error {
    /// The library's errno and words, which are this thread's, straight after a call that failed.
    fn last() -> Error {
        let errno = std::io::Error::last_os_error().raw_os_error().unwrap_or(0);
        let why = unsafe { CStr::from_ptr(ffi::bts_why()) }.to_string_lossy().into_owned();
        Error { errno, why }
    }

    fn new(errno: i32, why: &str) -> Error {
        Error { errno, why: why.to_string() }
    }
}

pub type Result<T> = std::result::Result<T, Error>;

/// What a channel goes over.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub enum Transport {
    /// An L2CAP channel over LE, by its PSM.
    #[default]
    L2cap = 1,
    /// An RFCOMM channel over classic Bluetooth.
    Rfcomm = 2,
    /// The GATT channel of an LE link: for `connect` only.
    Gatt = 3,
}

/// 2 or 16 bytes, as the UUID is written.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Uuid(Vec<u8>);

impl Uuid {
    pub fn from_u16(v: u16) -> Uuid {
        Uuid(v.to_be_bytes().to_vec())
    }

    /// `"ff10"` or `"6e400001-b5a3-f393-e0a9-e50e24dcca9e"`.
    pub fn parse(s: &str) -> Option<Uuid> {
        let hex: Vec<u8> = s.bytes().filter(|b| *b != b'-').collect();
        if hex.len() != 4 && hex.len() != 32 {
            return None;
        }
        let digit = |b: u8| (b as char).to_digit(16).map(|d| d as u8);
        hex.chunks(2).map(|p| Some(digit(p[0])? << 4 | digit(p[1])?)).collect::<Option<Vec<u8>>>().map(Uuid)
    }

    fn reversed(&self) -> Vec<u8> {
        self.0.iter().rev().copied().collect()
    }

    /// The bytes, as the UUID is written.
    pub fn as_bytes(&self) -> &[u8] {
        &self.0
    }
}

/// As [`Uuid::parse`] takes it: `ff10` or `6e400001-b5a3-f393-e0a9-e50e24dcca9e`.
impl fmt::Display for Uuid {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        for (i, b) in self.0.iter().enumerate() {
            if self.0.len() == 16 && matches!(i, 4 | 6 | 8 | 10) {
                f.write_str("-")?;
            }
            write!(f, "{b:02x}")?;
        }
        Ok(())
    }
}

/// Which adapter to join, and under what name.
#[derive(Default)]
pub struct Config<'a> {
    /// This program, unique on the machine.
    pub name: &'a str,
    /// `"hci0"`, an address, or `None` for the first.
    pub adapter: Option<&'a str>,
    pub run_dir: Option<&'a str>,
    pub key_dir: Option<&'a str>,
}

/// A device that a scan heard. `data` is its advertisement as it was on air.
#[derive(Debug, Clone)]
pub struct Device {
    pub address: String,
    pub random: bool,
    pub rssi: i32,
    pub connectable: bool,
    pub data: Vec<u8>,
}

impl Device {
    /// The device's name, if its advertisement has one.
    pub fn name(&self) -> Option<String> {
        let d = &self.data;
        let mut i = 0;
        while i + 1 < d.len() && d[i] != 0 {
            let end = i + 1 + d[i] as usize;
            if (d[i + 1] == 0x08 || d[i + 1] == 0x09) && end <= d.len() {
                return Some(String::from_utf8_lossy(&d[i + 2..end]).into_owned());
            }
            i = end;
        }
        None
    }
}

/// An advertisement: `data` as it goes on air, or a `name`.
#[derive(Default)]
pub struct Advert<'a> {
    pub data: Option<&'a [u8]>,
    pub scan_response: &'a [u8],
    pub name: &'a str,
    pub connectable: bool,
    /// The interval in ms; 0 for the kernel's.
    pub min_ms: u32,
    pub max_ms: u32,
}

/// What to scan for. `service` filters on a service's UUID; or give `ad_type` and `value`.
#[derive(Default)]
pub struct Scan<'a> {
    /// Ask each device, which also gets its name.
    pub active: bool,
    pub service: Option<Uuid>,
    pub ad_type: u8,
    pub value: &'a [u8],
    pub repeat_ms: u32,
}

/// What to listen on. With `service_uuid` an RFCOMM listener is a service that devices can find.
#[derive(Default)]
pub struct Listen<'a> {
    pub transport: Transport,
    /// The PSM or channel; 0 for a free one.
    pub number: u32,
    pub encrypted: bool,
    pub service_uuid: Option<Uuid>,
    pub service_name: Option<&'a str>,
}

/// One characteristic of a GATT service. A `read` that gives `None`, or a `write` that gives `false`, refuses the request.
pub struct Characteristic {
    pub uuid: Uuid,
    pub read: Option<Box<dyn FnMut(&str) -> Option<Vec<u8>>>>,
    pub write: Option<Box<dyn FnMut(&str, &[u8]) -> bool>>,
    pub notify: bool,
    pub subscribed: Option<Box<dyn FnMut(&str, bool)>>,
    pub encrypted: bool,
}

/// A channel to open.
#[derive(Default)]
pub struct Target<'a> {
    pub address: &'a str,
    /// An LE random address: a scan says so.
    pub random: bool,
    pub transport: Transport,
    pub number: u32,
    pub encrypted: bool,
    /// Pair first, if the devices are not paired.
    pub pair: bool,
}

/// A GATT connection to open.
#[derive(Default)]
pub struct GattTarget<'a> {
    pub address: &'a str,
    /// An LE random address: a scan says so.
    pub random: bool,
    pub encrypted: bool,
    /// Pair first, if the devices are not paired.
    pub pair: bool,
}

/// A characteristic of another device, as its GATT server describes it. `read`, `write` and
/// `subscribe` of a [`GattClient`] take its `handle`.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct RemoteCharacteristic {
    pub handle: u32,
    /// The bits that the device gives: 0x02 read, 0x04 write without an answer, 0x08 write, 0x10 notify, 0x20 indicate.
    pub properties: u32,
    pub uuid: Uuid,
    /// The service that the characteristic is in.
    pub service_uuid: Uuid,
    pub service_handle: u32,
}

impl RemoteCharacteristic {
    pub fn readable(&self) -> bool {
        self.properties & 0x02 != 0
    }

    pub fn writable(&self) -> bool {
        self.properties & 0x08 != 0
    }

    pub fn writable_without_answer(&self) -> bool {
        self.properties & 0x04 != 0
    }

    /// It notifies or indicates: `subscribe` asks for whichever the device has.
    pub fn notifies(&self) -> bool {
        self.properties & 0x30 != 0
    }
}

/// A descriptor of another device's characteristic. It is read and written by its handle, as a
/// characteristic's value is.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct RemoteDescriptor {
    pub handle: u32,
    /// The handle of the characteristic that it belongs to.
    pub characteristic: u32,
    pub uuid: Uuid,
}

/// Why a read, a write or a subscription did not happen.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum GattError {
    /// The device refused, with this error code of the Attribute Protocol (0x05: it wants the
    /// link authenticated first).
    Device(u8),
    /// The connection went before the answer came.
    Disconnected,
}

impl fmt::Display for GattError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            GattError::Device(code) => write!(f, "the device refused, with error {code:#04x}"),
            GattError::Disconnected => f.write_str("the GATT connection has gone"),
        }
    }
}

impl std::error::Error for GattError {}

/// How a read, a write or a subscription went.
pub type GattResult<T> = std::result::Result<T, GattError>;

fn gatt_status(status: c_int) -> GattResult<()> {
    match status {
        0 => Ok(()),
        s if s < 0 => Err(GattError::Disconnected),
        s => Err(GattError::Device(s as u8)),
    }
}

/// The clients that the library may still call for. The adapter has them, so that none outlives it there.
type Clients = RefCell<Vec<Rc<ClientState>>>;

/// What a GATT client is here. The library has its address, without owning it: the adapter's
/// list owns it for as long as the library can call with it.
struct ClientState {
    /// The library's client; null before the connection is there, and after it has ended.
    g: Cell<*mut ffi::bts_gattc>,
    address: String,
    mtu: Cell<u32>,
    characteristics: RefCell<Vec<RemoteCharacteristic>>,
    descriptors: RefCell<Vec<RemoteDescriptor>>,
    connected: RefCell<Option<Box<dyn FnOnce(Result<GattClient>)>>>,
    notify: RefCell<Option<Box<dyn FnMut(u32, &[u8])>>>,
    disconnect: RefCell<Option<Box<dyn FnOnce()>>>,
    clients: Weak<Clients>,
}

impl ClientState {
    /// The library does not call with this client any more, and is not called with it: out of the adapter's list.
    fn over(self: &Rc<Self>) {
        self.g.set(std::ptr::null_mut());
        let mine = self.clients.upgrade().and_then(|all| {
            let mut all = all.borrow_mut();
            let at = all.iter().position(|c| Rc::ptr_eq(c, self));
            at.map(|at| all.swap_remove(at))
        });
        drop(mine); // with the list free again: what is dropped here may close another client
    }

    /// The closures go, and with them what they hold: a client of its own in one would keep itself for ever.
    fn forget_closures(&self) {
        let notify = self.notify.borrow_mut().take();
        let disconnect = self.disconnect.borrow_mut().take();
        let connected = self.connected.borrow_mut().take();
        drop((notify, disconnect, connected));
    }
}

/// A connection to another device's GATT server. [`Adapter::gatt_connect`] makes one.
///
/// `read`, `write` and `subscribe` take a characteristic's handle and a closure that hears how it
/// went, from `dispatch`. The connection is closed when the client is dropped. After that, and
/// after the device has gone, each of them gives an error with errno `ENOTCONN` (107 on most machines).
pub struct GattClient {
    state: Rc<ClientState>,
}

impl fmt::Debug for GattClient {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("GattClient").field("address", &self.state.address).field("connected", &self.is_connected()).finish()
    }
}

/// The state that USER is of. The adapter's list holds it whenever the library calls with it.
unsafe fn client_state(user: *mut c_void) -> Rc<ClientState> {
    let state = user as *const ClientState;
    Rc::increment_strong_count(state);
    Rc::from_raw(state)
}

fn uuid_from(bytes: &[u8; 16], len: c_uint) -> Uuid {
    Uuid(bytes[..(len as usize).min(16)].to_vec())
}

unsafe extern "C" fn on_gatt_connected(_b: *mut ffi::bts, g: *mut ffi::bts_gattc, user: *mut c_void) {
    let state = client_state(user);
    let done = state.connected.borrow_mut().take();
    if g.is_null() {
        let e = Error::last();
        state.over(); // the library frees its client after this call
        state.forget_closures();
        if let Some(done) = done {
            done(Err(e));
        }
        return;
    }
    let mut chrcs: *const ffi::bts_gattc_chrc = std::ptr::null();
    let n = ffi::bts_gattc_table(g, &mut chrcs) as usize;
    let table = if n == 0 { &[][..] } else { std::slice::from_raw_parts(chrcs, n) };
    *state.characteristics.borrow_mut() = table
        .iter()
        .map(|c| RemoteCharacteristic {
            handle: c.handle,
            properties: c.properties,
            uuid: uuid_from(&c.uuid, c.uuid_len),
            service_uuid: uuid_from(&c.service, c.service_len),
            service_handle: c.service_handle,
        })
        .collect();
    let mut descs: *const ffi::bts_gattc_desc = std::ptr::null();
    let n = ffi::bts_gattc_descriptors(g, &mut descs) as usize;
    let table = if n == 0 { &[][..] } else { std::slice::from_raw_parts(descs, n) };
    *state.descriptors.borrow_mut() =
        table.iter().map(|d| RemoteDescriptor { handle: d.handle, characteristic: d.characteristic, uuid: uuid_from(&d.uuid, d.uuid_len) }).collect();
    state.mtu.set(ffi::bts_gattc_mtu(g));
    state.g.set(g);
    let client = GattClient { state };
    match done {
        Some(done) => done(Ok(client)),
        None => drop(client), // and with that closed
    }
}

unsafe extern "C" fn on_gatt_disconnected(_g: *mut ffi::bts_gattc, user: *mut c_void) {
    let state = client_state(user);
    let heard = state.disconnect.borrow_mut().take();
    state.over(); // the library frees its client after this call
    state.forget_closures();
    if let Some(heard) = heard {
        heard();
    }
}

unsafe extern "C" fn on_gatt_notified(_g: *mut ffi::bts_gattc, handle: c_uint, data: *const u8, len: c_uint, user: *mut c_void) {
    let state = client_state(user);
    // out of its place while it runs: it may close the client, or give another closure
    let Some(mut heard) = state.notify.borrow_mut().take() else { return };
    heard(handle, if len == 0 { &[] } else { std::slice::from_raw_parts(data, len as usize) });
    if !state.g.get().is_null() {
        let mut place = state.notify.borrow_mut();
        if place.is_none() {
            *place = Some(heard);
            return;
        }
    }
    drop(heard); // with its place free again
}

type ReadDone = Box<dyn FnOnce(GattResult<Vec<u8>>)>;
type GattDone = Box<dyn FnOnce(GattResult<()>)>;

unsafe extern "C" fn on_gatt_read(_g: *mut ffi::bts_gattc, status: c_int, data: *const u8, len: c_uint, user: *mut c_void) {
    let done: Box<ReadDone> = Box::from_raw(user as *mut ReadDone);
    done(gatt_status(status).map(|()| if len == 0 { Vec::new() } else { std::slice::from_raw_parts(data, len as usize).to_vec() }));
}

unsafe extern "C" fn on_gatt_done(_g: *mut ffi::bts_gattc, status: c_int, user: *mut c_void) {
    let done: Box<GattDone> = Box::from_raw(user as *mut GattDone);
    done(gatt_status(status));
}

impl GattClient {
    /// The device's address, as it was given.
    pub fn address(&self) -> &str {
        &self.state.address
    }

    /// False after `close`, and after the device has gone.
    pub fn is_connected(&self) -> bool {
        !self.state.g.get().is_null()
    }

    /// Every characteristic that the device has, with the service it is in.
    pub fn characteristics(&self) -> Vec<RemoteCharacteristic> {
        self.state.characteristics.borrow().clone()
    }

    /// The descriptors that the device's characteristics have.
    pub fn descriptors(&self) -> Vec<RemoteDescriptor> {
        self.state.descriptors.borrow().clone()
    }

    /// The size of a packet, as the devices agreed. A write without an answer holds 3 bytes less.
    pub fn mtu(&self) -> u32 {
        self.state.mtu.get()
    }

    /// Hear each notification: the characteristic's handle, and its new value.
    pub fn on_notify(&self, f: impl FnMut(u32, &[u8]) + 'static) {
        if self.is_connected() {
            let old = self.state.notify.borrow_mut().replace(Box::new(f));
            drop(old);
        }
    }

    /// Hear that the device has gone. It is not called after `close`.
    pub fn on_disconnect(&self, f: impl FnOnce() + 'static) {
        if self.is_connected() {
            let old = self.state.disconnect.borrow_mut().replace(Box::new(f));
            drop(old);
        }
    }

    fn live(&self) -> Result<*mut ffi::bts_gattc> {
        let g = self.state.g.get();
        if g.is_null() {
            return Err(Error::new(enotconn(), &format!("the GATT connection to {} is not there", self.state.address)));
        }
        Ok(g)
    }

    /// Read a characteristic, or a descriptor. The closure is called from `dispatch` with the value, or with why not.
    pub fn read(&self, handle: u32, done: impl FnOnce(GattResult<Vec<u8>>) + 'static) -> Result<()> {
        let g = self.live()?;
        let done: Box<ReadDone> = Box::new(Box::new(done));
        let user = Box::into_raw(done);
        if unsafe { ffi::bts_gattc_read(g, handle, Some(on_gatt_read), user as *mut c_void) } < 0 {
            let e = Error::last();
            drop(unsafe { Box::from_raw(user) });
            return Err(e);
        }
        Ok(())
    }

    /// Write a characteristic, or a descriptor. With an answer the device confirms it, and up to
    /// 512 bytes go. Without one it is sent and not confirmed, and has to fit in a packet.
    pub fn write(&self, handle: u32, data: &[u8], with_answer: bool, done: impl FnOnce(GattResult<()>) + 'static) -> Result<()> {
        let g = self.live()?;
        let done: Box<GattDone> = Box::new(Box::new(done));
        let user = Box::into_raw(done);
        let sent = unsafe {
            ffi::bts_gattc_write(g, handle, data.as_ptr() as *const c_void, data.len() as c_uint, with_answer as c_int, Some(on_gatt_done), user as *mut c_void)
        };
        if sent < 0 {
            let e = Error::last();
            drop(unsafe { Box::from_raw(user) });
            return Err(e);
        }
        Ok(())
    }

    /// Ask for a characteristic's notifications, or stop them. They go to the closure of `on_notify`.
    pub fn subscribe(&self, handle: u32, on: bool, done: impl FnOnce(GattResult<()>) + 'static) -> Result<()> {
        let g = self.live()?;
        let done: Box<GattDone> = Box::new(Box::new(done));
        let user = Box::into_raw(done);
        if unsafe { ffi::bts_gattc_subscribe(g, handle, on as c_int, Some(on_gatt_done), user as *mut c_void) } < 0 {
            let e = Error::last();
            drop(unsafe { Box::from_raw(user) });
            return Err(e);
        }
        Ok(())
    }

    /// End the connection from this side. What was asked and not answered yet hears `Disconnected`,
    /// from the next `dispatch`. Closing twice does nothing.
    pub fn close(&self) {
        let g = self.state.g.get();
        if g.is_null() {
            return;
        }
        unsafe { ffi::bts_gattc_close(g) }; // the library calls nothing of the client's own after this, and frees it later
        self.state.over();
        self.state.forget_closures();
    }
}

impl Drop for GattClient {
    fn drop(&mut self) {
        self.close();
    }
}

/// The closures of one item, in a box whose address the library has.
#[derive(Default)]
struct Callbacks {
    state: Option<Box<dyn FnMut(&str)>>,
    found: Option<Box<dyn FnMut(&Device)>>,
    accepted: Option<Box<dyn FnMut(OwnedFd, &str)>>,
    allow: Option<Box<dyn FnMut(&str) -> bool>>,
    paired: Option<Box<dyn FnMut(&str, bool)>>,
    chrcs: Vec<Characteristic>,
}

/// An adapter that this program has joined.
pub struct Adapter {
    b: *mut ffi::bts,
    clients: Rc<Clients>,
    _not_send: PhantomData<Rc<()>>,
}

/// Something that was added. It is removed when it is dropped.
pub struct Item<'a> {
    it: *mut ffi::bts_item,
    cb: Box<RefCell<Callbacks>>,
    _adapter: PhantomData<&'a Adapter>,
}

fn peer_str<'a>(p: *const ffi::bts_peer) -> std::borrow::Cow<'a, str> {
    unsafe { CStr::from_ptr((*p).address) }.to_string_lossy()
}

unsafe extern "C" fn on_notice(_it: *mut ffi::bts_item, state: c_int, user: *mut c_void) {
    let cb = &*(user as *const RefCell<Callbacks>);
    if let Ok(mut cb) = cb.try_borrow_mut() {
        if let Some(f) = cb.state.as_mut() {
            f(["pending", "up", "down"][state as usize]);
        }
    }
}

unsafe extern "C" fn on_found(_it: *mut ffi::bts_item, d: *const ffi::bts_found, user: *mut c_void) {
    let cb = &*(user as *const RefCell<Callbacks>);
    let d = &*d;
    let device = Device {
        address: CStr::from_ptr(d.address).to_string_lossy().into_owned(),
        random: d.random != 0,
        rssi: d.rssi,
        connectable: d.connectable != 0,
        data: std::slice::from_raw_parts(d.data, d.data_len as usize).to_vec(),
    };
    if let Ok(mut cb) = cb.try_borrow_mut() {
        if let Some(f) = cb.found.as_mut() {
            f(&device);
        }
    }
}

unsafe extern "C" fn on_accepted(_it: *mut ffi::bts_item, fd: c_int, p: *const ffi::bts_peer, user: *mut c_void) {
    let cb = &*(user as *const RefCell<Callbacks>);
    let channel = OwnedFd::from_raw_fd(fd);
    if let Ok(mut cb) = cb.try_borrow_mut() {
        if let Some(f) = cb.accepted.as_mut() {
            f(channel, &peer_str(p));
        }
    }
}

unsafe extern "C" fn on_allow(_it: *mut ffi::bts_item, p: *const ffi::bts_peer, user: *mut c_void) -> c_int {
    let cb = &*(user as *const RefCell<Callbacks>);
    match cb.try_borrow_mut() {
        Ok(mut cb) => cb.allow.as_mut().map_or(1, |f| f(&peer_str(p)) as c_int),
        Err(_) => 0,
    }
}

unsafe extern "C" fn on_paired(_it: *mut ffi::bts_item, p: *const ffi::bts_peer, ok: c_int, user: *mut c_void) {
    let cb = &*(user as *const RefCell<Callbacks>);
    if let Ok(mut cb) = cb.try_borrow_mut() {
        if let Some(f) = cb.paired.as_mut() {
            f(&peer_str(p), ok != 0);
        }
    }
}

unsafe extern "C" fn on_read(_it: *mut ffi::bts_item, chrc: c_uint, p: *const ffi::bts_peer, out: *mut u8, user: *mut c_void) -> c_int {
    let cb = &*(user as *const RefCell<Callbacks>);
    let Ok(mut cb) = cb.try_borrow_mut() else { return -1 };
    let Some(read) = cb.chrcs.get_mut(chrc as usize).and_then(|c| c.read.as_mut()) else { return -1 };
    match read(&peer_str(p)) {
        Some(v) if v.len() <= 512 => {
            std::ptr::copy_nonoverlapping(v.as_ptr(), out, v.len());
            v.len() as c_int
        }
        _ => -1,
    }
}

unsafe extern "C" fn on_write(_it: *mut ffi::bts_item, chrc: c_uint, p: *const ffi::bts_peer, data: *const u8, len: c_uint, user: *mut c_void) -> c_int {
    let cb = &*(user as *const RefCell<Callbacks>);
    let Ok(mut cb) = cb.try_borrow_mut() else { return -1 };
    let Some(write) = cb.chrcs.get_mut(chrc as usize).and_then(|c| c.write.as_mut()) else { return -1 };
    if write(&peer_str(p), std::slice::from_raw_parts(data, len as usize)) { 0 } else { -1 }
}

unsafe extern "C" fn on_subscribed(_it: *mut ffi::bts_item, chrc: c_uint, p: *const ffi::bts_peer, on: c_int, user: *mut c_void) {
    let cb = &*(user as *const RefCell<Callbacks>);
    if let Ok(mut cb) = cb.try_borrow_mut() {
        if let Some(f) = cb.chrcs.get_mut(chrc as usize).and_then(|c| c.subscribed.as_mut()) {
            f(&peer_str(p), on != 0);
        }
    }
}

type Done = Box<dyn FnOnce(Result<OwnedFd>)>;

unsafe extern "C" fn on_done(_b: *mut ffi::bts, fd: c_int, user: *mut c_void) {
    let done: Box<Done> = Box::from_raw(user as *mut Done);
    if fd < 0 {
        done(Err(Error::last()));
    } else {
        done(Ok(OwnedFd::from_raw_fd(fd)));
    }
}

fn enotconn() -> i32 {
    unsafe { ffi::btshare_rs_enotconn() }
}

fn etimedout() -> i32 {
    unsafe { ffi::btshare_rs_etimedout() }
}

fn cstring(s: &str) -> Result<CString> {
    CString::new(s).map_err(|_| Error::new(22, "a string with a zero byte in it"))
}

impl Adapter {
    /// Join an adapter. With errno `EADDRINUSE` (98) when bluetoothd or another program that does
    /// not share has it.
    pub fn join(c: Config) -> Result<Adapter> {
        let name = cstring(c.name)?;
        let adapter = c.adapter.map(cstring).transpose()?;
        let run_dir = c.run_dir.map(cstring).transpose()?;
        let key_dir = c.key_dir.map(cstring).transpose()?;
        let opt = |s: &Option<CString>| s.as_ref().map_or(std::ptr::null(), |s| s.as_ptr());
        let config = ffi::bts_config {
            name: name.as_ptr(),
            adapter: opt(&adapter),
            events: std::ptr::null(),
            user: std::ptr::null_mut(),
            run_dir: opt(&run_dir),
            key_dir: opt(&key_dir),
        };
        let b = unsafe { ffi::bts_join(&config) };
        if b.is_null() {
            return Err(Error::last());
        }
        Ok(Adapter { b, clients: Rc::default(), _not_send: PhantomData })
    }

    /// The adapter's address.
    pub fn address(&self) -> String {
        unsafe { CStr::from_ptr(ffi::bts_adapter(self.b)) }.to_string_lossy().into_owned()
    }

    /// N in hciN now; -1 while the adapter is gone.
    pub fn index(&self) -> i32 {
        unsafe { ffi::bts_index(self.b) }
    }

    /// How many devices had keys at the last load.
    pub fn keys(&self) -> i32 {
        unsafe { ffi::bts_keys(self.b) }
    }

    /// A file descriptor that is readable when the library has something to do.
    pub fn fd(&self) -> RawFd {
        unsafe { ffi::bts_fd(self.b) }
    }

    /// Let the library work, and call the program's closures.
    pub fn dispatch(&self) -> Result<()> {
        if unsafe { ffi::bts_dispatch(self.b) } < 0 {
            return Err(Error::new(5, "the kernel's Bluetooth management socket has failed"));
        }
        Ok(())
    }

    /// Dispatch for a time (`None`: for ever), or until the closure says so.
    pub fn run(&self, time: Option<Duration>, mut until: impl FnMut() -> bool) -> Result<()> {
        let end = time.map(|t| Instant::now() + t);
        while !until() {
            let mut wait = 200i32;
            if let Some(end) = end {
                let left = end.saturating_duration_since(Instant::now());
                if left.is_zero() {
                    break;
                }
                wait = wait.min(left.as_millis() as i32).max(1);
            }
            let mut p = ffi::pollfd { fd: self.fd(), events: 1, revents: 0 };
            if unsafe { ffi::poll(&mut p, 1, wait) } > 0 {
                self.dispatch()?;
            }
        }
        Ok(())
    }

    fn add(&self, mut spec: ffi::bts_spec, cb: Callbacks) -> Result<Item<'_>> {
        let cb = Box::new(RefCell::new(cb));
        spec.notice = Some(on_notice);
        spec.user = &*cb as *const RefCell<Callbacks> as *mut c_void;
        let it = unsafe { ffi::bts_add(self.b, &spec) };
        if it.is_null() {
            return Err(Error::last());
        }
        Ok(Item { it, cb, _adapter: PhantomData })
    }

    /// Advertise. The library keeps the advertisement on air.
    pub fn advertise(&self, a: Advert) -> Result<Item<'_>> {
        let named;
        let data = match a.data {
            Some(d) => d,
            None => {
                let n = &a.name.as_bytes()[..a.name.len().min(26)];
                named = [&[n.len() as u8 + 1, 0x09][..], n].concat();
                &named[..]
            }
        };
        let spec = ffi::bts_spec::new(ffi::BTS_ADVERT, ffi::bts_spec_u {
            advert: ffi::bts_advert {
                data: data.as_ptr() as *const c_void,
                data_len: data.len() as c_uint,
                scan_rsp: a.scan_response.as_ptr() as *const c_void,
                scan_rsp_len: a.scan_response.len() as c_uint,
                connectable: a.connectable as c_int,
                discoverable: a.connectable as c_int,
                min_ms: a.min_ms,
                max_ms: if a.max_ms == 0 { a.min_ms } else { a.max_ms },
            },
        });
        self.add(spec, Callbacks::default())
    }

    /// Scan: the closure is called for each device heard.
    pub fn scan(&self, s: Scan, found: impl FnMut(&Device) + 'static) -> Result<Item<'_>> {
        let reversed = s.service.as_ref().map(Uuid::reversed); // on air the UUID's last byte comes first
        let (ad_type, value): (u8, &[u8]) = match &reversed {
            Some(r) => (if r.len() == 16 { 0x07 } else { 0x03 }, r),
            None => (s.ad_type, s.value),
        };
        let spec = ffi::bts_spec::new(ffi::BTS_SCAN, ffi::bts_spec_u {
            scan: ffi::bts_scan {
                active: s.active as c_int,
                ad_type,
                value: value.as_ptr() as *const c_void,
                value_len: value.len() as c_uint,
                repeat_ms: s.repeat_ms,
                found: Some(on_found),
            },
        });
        self.add(spec, Callbacks { found: Some(Box::new(found)), ..Default::default() })
    }

    /// Listen: the closure is given each connection, as a file descriptor that is the program's.
    pub fn listen(&self, l: Listen, accepted: impl FnMut(OwnedFd, &str) + 'static) -> Result<Item<'_>> {
        let name = l.service_name.map(cstring).transpose()?;
        let uuid = l.service_uuid.as_ref().map(|u| &u.0[..]).unwrap_or(&[]);
        let spec = ffi::bts_spec::new(ffi::BTS_LISTEN, ffi::bts_spec_u {
            listen: ffi::bts_listen {
                transport: l.transport as c_int,
                number: l.number,
                security: l.encrypted as c_int,
                accepted: Some(on_accepted),
                service_uuid: if uuid.is_empty() { std::ptr::null() } else { uuid.as_ptr() },
                service_uuid_len: uuid.len() as c_uint,
                service_name: name.as_ref().map_or(std::ptr::null(), |n| n.as_ptr()),
            },
        });
        self.add(spec, Callbacks { accepted: Some(Box::new(accepted)), ..Default::default() })
    }

    /// Let other devices pair with this machine, for some seconds (0: until the item is dropped).
    pub fn pairing_window(
        &self,
        seconds: u32,
        allow: Option<Box<dyn FnMut(&str) -> bool>>,
        paired: Option<Box<dyn FnMut(&str, bool)>>,
    ) -> Result<Item<'_>> {
        let spec = ffi::bts_spec::new(ffi::BTS_PAIRING, ffi::bts_spec_u {
            pairing: ffi::bts_pairing {
                seconds,
                allow: if allow.is_some() { Some(on_allow) } else { None },
                paired: Some(on_paired),
                discoverable: 0,
                store: None,
            },
        });
        self.add(spec, Callbacks { allow, paired, ..Default::default() })
    }

    /// Offer a GATT service. `Item::notify` takes an index into the characteristics.
    pub fn gatt_service(&self, uuid: &Uuid, chrcs: Vec<Characteristic>) -> Result<Item<'_>> {
        let array: Vec<ffi::bts_chrc> = chrcs
            .iter()
            .map(|c| ffi::bts_chrc {
                uuid: c.uuid.0.as_ptr(),
                uuid_len: c.uuid.0.len() as c_uint,
                properties: (if c.read.is_some() { 0x02 } else { 0 }) | (if c.write.is_some() { 0x08 } else { 0 }) | (if c.notify { 0x10 } else { 0 }),
                encrypted: c.encrypted as c_int,
            })
            .collect();
        let spec = ffi::bts_spec::new(ffi::BTS_GATT_SERVICE, ffi::bts_spec_u {
            gatt: ffi::bts_gatt {
                uuid: uuid.0.as_ptr(),
                uuid_len: uuid.0.len() as c_uint,
                chrcs: array.as_ptr(),
                n_chrcs: array.len() as c_uint,
                read: Some(on_read),
                write: Some(on_write),
                subscribed: Some(on_subscribed),
            },
        });
        self.add(spec, Callbacks { chrcs, ..Default::default() })
    }

    /// Start opening a channel. The closure is called from `dispatch` with the channel, or with why not.
    pub fn connect(&self, t: Target, done: impl FnOnce(Result<OwnedFd>) + 'static) -> Result<()> {
        let address = cstring(t.address)?;
        let done: Box<Done> = Box::new(Box::new(done));
        let user = Box::into_raw(done);
        let target = ffi::bts_target {
            address: address.as_ptr(),
            random: t.random as c_int,
            transport: t.transport as c_int,
            number: t.number,
            security: t.encrypted as c_int,
            pair: t.pair as c_int,
            done: Some(on_done),
            user: user as *mut c_void,
        };
        if unsafe { ffi::bts_connect(self.b, &target) } < 0 {
            let e = Error::last();
            drop(unsafe { Box::from_raw(user) });
            return Err(e);
        }
        Ok(())
    }

    /// `connect`, and run until the channel is open or the attempt has failed.
    pub fn connect_wait(&self, t: Target, timeout: Duration) -> Result<OwnedFd> {
        let address = t.address.to_string();
        let result = Rc::new(RefCell::new(None));
        let slot = result.clone();
        self.connect(t, move |r| *slot.borrow_mut() = Some(r))?;
        self.run(Some(timeout), || result.borrow().is_some())?;
        let r = result.borrow_mut().take();
        r.unwrap_or_else(|| Err(Error::new(etimedout(), &format!("no answer from {address}"))))
    }

    /// Start a connection to a device's GATT server. The closure is called from `dispatch`, when
    /// the library has read what the device has: with the client, or with why not. The kernel lets
    /// one program at a time be the GATT client of a device: a second one hears errno `EBUSY` (16).
    pub fn gatt_connect(&self, t: GattTarget, done: impl FnOnce(Result<GattClient>) + 'static) -> Result<()> {
        let address = cstring(t.address)?;
        let state = Rc::new(ClientState {
            g: Cell::new(std::ptr::null_mut()),
            address: t.address.to_string(),
            mtu: Cell::new(23),
            characteristics: RefCell::default(),
            descriptors: RefCell::default(),
            connected: RefCell::new(Some(Box::new(done))),
            notify: RefCell::new(None),
            disconnect: RefCell::new(None),
            clients: Rc::downgrade(&self.clients),
        });
        let target = ffi::bts_gatt_target {
            address: address.as_ptr(),
            random: t.random as c_int,
            security: t.encrypted as c_int,
            pair: t.pair as c_int,
            connected: Some(on_gatt_connected),
            disconnected: Some(on_gatt_disconnected),
            notified: Some(on_gatt_notified),
            user: Rc::as_ptr(&state) as *mut c_void,
        };
        self.clients.borrow_mut().push(state.clone()); // kept until the library has ended it, whatever the program keeps
        if unsafe { ffi::bts_gatt_connect(self.b, &target) } < 0 {
            let e = Error::last();
            state.over();
            state.forget_closures();
            return Err(e);
        }
        Ok(())
    }

    /// `gatt_connect`, and run until the client is there or the attempt has failed.
    pub fn gatt_connect_wait(&self, t: GattTarget, timeout: Duration) -> Result<GattClient> {
        let address = t.address.to_string();
        let result = Rc::new(RefCell::new(None));
        let slot = result.clone();
        self.gatt_connect(t, move |r| *slot.borrow_mut() = Some(r))?;
        self.run(Some(timeout), || result.borrow().is_some())?;
        let r = result.borrow_mut().take();
        r.unwrap_or_else(|| Err(Error::new(etimedout(), &format!("no answer from {address}"))))
    }

    /// Close a channel that `listen` or `connect` gave, and end the device's link when no
    /// program uses the device any more. Dropping the `OwnedFd` closes the channel too, but the
    /// library then keeps its record of it until the adapter is left, and with it the link.
    pub fn disconnect(&self, channel: impl Into<OwnedFd>) {
        unsafe { ffi::bts_disconnect(self.b, channel.into().into_raw_fd()) }
    }

    /// Forget the pairing with a device.
    pub fn forget(&self, address: &str) -> Result<()> {
        let address = cstring(address)?;
        if unsafe { ffi::bts_forget(self.b, address.as_ptr()) } < 0 {
            return Err(Error::last());
        }
        Ok(())
    }
}

impl Drop for Adapter {
    fn drop(&mut self) {
        // The library ends its GATT clients at the leave, without a word. What the program still
        // has of them is closed from here on, and they are kept until the library has gone.
        let clients: Vec<Rc<ClientState>> = self.clients.borrow_mut().drain(..).collect();
        for c in &clients {
            c.g.set(std::ptr::null_mut());
        }
        unsafe { ffi::bts_leave(self.b) }
        for c in &clients {
            c.forget_closures();
        }
    }
}

impl Item<'_> {
    /// `"pending"`, `"up"` or `"down"`.
    pub fn state(&self) -> &'static str {
        ["pending", "up", "down"][unsafe { ffi::bts_state(self.it) } as usize]
    }

    /// Hear of each change of state.
    pub fn on_state(&self, f: impl FnMut(&str) + 'static) {
        self.cb.borrow_mut().state = Some(Box::new(f));
    }

    /// A listener's PSM or RFCOMM channel.
    pub fn number(&self) -> u32 {
        unsafe { ffi::bts_number(self.it) }
    }

    /// A new value of a GATT service's characteristic, to the devices that subscribed.
    pub fn notify(&self, characteristic: u32, data: &[u8]) -> Result<()> {
        if unsafe { ffi::bts_notify(self.it, characteristic, data.as_ptr() as *const c_void, data.len() as c_uint) } < 0 {
            return Err(Error::last());
        }
        Ok(())
    }
}

impl Drop for Item<'_> {
    fn drop(&mut self) {
        unsafe { ffi::bts_remove(self.it) }
    }
}

#[allow(dead_code)]
fn _c_char_is_used(_: *const c_char) {}

#[cfg(test)]
mod tests {
    //! The GATT client's side of the library's calls, with no library behind it: the functions
    //! that the library calls are called from here, as it would.
    use super::*;

    fn state(clients: &Rc<Clients>, done: impl FnOnce(Result<GattClient>) + 'static) -> Rc<ClientState> {
        let state = Rc::new(ClientState {
            g: Cell::new(std::ptr::null_mut()),
            address: "AA:BB:CC:DD:EE:FF".to_string(),
            mtu: Cell::new(23),
            characteristics: RefCell::default(),
            descriptors: RefCell::default(),
            connected: RefCell::new(Some(Box::new(done))),
            notify: RefCell::new(None),
            disconnect: RefCell::new(None),
            clients: Rc::downgrade(clients),
        });
        clients.borrow_mut().push(state.clone());
        state
    }

    fn user(state: &Rc<ClientState>) -> *mut c_void {
        Rc::as_ptr(state) as *mut c_void
    }

    /// A client as it is after the connection: the library's own is an address that nothing here follows.
    fn connected(clients: &Rc<Clients>) -> (GattClient, Weak<ClientState>) {
        let state = state(clients, |_| ());
        state.g.set(std::ptr::NonNull::<ffi::bts_gattc>::dangling().as_ptr());
        let weak = Rc::downgrade(&state);
        (GattClient { state }, weak)
    }

    /// The same as `close`, without the call to the library, which has no client here.
    fn end(client: &GattClient) {
        client.state.over();
        client.state.forget_closures();
    }

    #[test]
    fn a_connection_that_fails_is_heard_and_leaves_nothing() {
        let clients: Rc<Clients> = Rc::default();
        let heard = Rc::new(RefCell::new(None));
        let slot = heard.clone();
        let state = state(&clients, move |r| *slot.borrow_mut() = Some(r.map(|_| ())));
        let (weak, at) = (Rc::downgrade(&state), user(&state));
        drop(state);
        unsafe { on_gatt_connected(std::ptr::null_mut(), std::ptr::null_mut(), at) };
        assert!(matches!(*heard.borrow(), Some(Err(_))));
        assert!(clients.borrow().is_empty());
        assert!(weak.upgrade().is_none(), "the state is freed");
        assert_eq!(Rc::strong_count(&heard), 1, "the closure is freed");
    }

    #[test]
    fn notifications_and_the_end() {
        let clients: Rc<Clients> = Rc::default();
        let (client, weak) = connected(&clients);
        let at = user(&client.state);
        let got = Rc::new(RefCell::new(Vec::new()));
        let (g1, g2) = (got.clone(), got.clone());
        client.on_notify(move |h, d| g1.borrow_mut().push((h, d.to_vec())));
        client.on_disconnect(move || g2.borrow_mut().push((0, b"gone".to_vec())));
        unsafe {
            on_gatt_notified(std::ptr::null_mut(), 7, b"ab".as_ptr(), 2, at);
            on_gatt_notified(std::ptr::null_mut(), 9, std::ptr::null(), 0, at);
            on_gatt_disconnected(std::ptr::null_mut(), at);
        }
        assert_eq!(*got.borrow(), vec![(7, b"ab".to_vec()), (9, vec![]), (0, b"gone".to_vec())]);
        assert_eq!(Rc::strong_count(&got), 1, "the closures are freed");
        assert!(clients.borrow().is_empty());
        assert!(!client.is_connected());
        for e in [client.read(1, |_| ()).unwrap_err(), client.write(1, b"x", true, |_| ()).unwrap_err(), client.subscribe(1, true, |_| ()).unwrap_err()] {
            assert_eq!(e.errno, enotconn());
            assert!(e.why.contains("AA:BB:CC:DD:EE:FF"));
        }
        client.close(); // nothing to close: the library is not called
        drop(client);
        assert!(weak.upgrade().is_none());
    }

    #[test]
    fn a_closure_may_end_its_own_client() {
        let clients: Rc<Clients> = Rc::default();
        let (client, weak) = connected(&clients);
        let at = user(&client.state);
        let client = Rc::new(client);
        let (mine, n) = (client.clone(), Rc::new(Cell::new(0)));
        let count = n.clone();
        client.on_notify(move |_, _| {
            count.set(count.get() + 1);
            end(&mine);
        });
        drop(client); // the closure has the only one now
        // the adapter's list still has the state, as it has while the library can call
        unsafe { on_gatt_notified(std::ptr::null_mut(), 7, b"ab".as_ptr(), 2, at) };
        assert_eq!(n.get(), 1);
        assert_eq!(Rc::strong_count(&n), 1, "the closure is freed, and its client with it");
        assert!(clients.borrow().is_empty());
        assert!(weak.upgrade().is_none());
    }

    #[test]
    fn a_closure_may_give_another() {
        let clients: Rc<Clients> = Rc::default();
        let (client, _) = connected(&clients);
        let at = user(&client.state);
        let client = Rc::new(client);
        let (mine, got) = (client.clone(), Rc::new(RefCell::new(Vec::new())));
        let (g1, g2) = (got.clone(), got.clone());
        client.on_notify(move |h, _| {
            g1.borrow_mut().push(h);
            let g = g2.clone();
            mine.on_notify(move |h, _| g.borrow_mut().push(h + 100));
        });
        unsafe {
            on_gatt_notified(std::ptr::null_mut(), 1, b"a".as_ptr(), 1, at);
            on_gatt_notified(std::ptr::null_mut(), 2, b"a".as_ptr(), 1, at);
        }
        assert_eq!(*got.borrow(), vec![1, 102]);
        end(&client);
        assert_eq!(Rc::strong_count(&got), 1);
    }

    #[test]
    fn answers() {
        let got = Rc::new(RefCell::new(Vec::new()));
        for (status, data) in [(0, &b"value"[..]), (5, &b""[..]), (-1, &b""[..])] {
            let g = got.clone();
            let done: Box<ReadDone> = Box::new(Box::new(move |r| g.borrow_mut().push(r)));
            unsafe { on_gatt_read(std::ptr::null_mut(), status, data.as_ptr(), data.len() as c_uint, Box::into_raw(done) as *mut c_void) };
        }
        assert_eq!(*got.borrow(), vec![Ok(b"value".to_vec()), Err(GattError::Device(5)), Err(GattError::Disconnected)]);
        assert_eq!(Rc::strong_count(&got), 1);
        let got = Rc::new(RefCell::new(Vec::new()));
        for status in [0, 3, -1] {
            let g = got.clone();
            let done: Box<GattDone> = Box::new(Box::new(move |r| g.borrow_mut().push(r)));
            unsafe { on_gatt_done(std::ptr::null_mut(), status, Box::into_raw(done) as *mut c_void) };
        }
        assert_eq!(*got.borrow(), vec![Ok(()), Err(GattError::Device(3)), Err(GattError::Disconnected)]);
    }

    #[test]
    fn uuids_are_written_as_they_are_read() {
        for s in ["ff10", "6e400001-b5a3-f393-e0a9-e50e24dcca9e"] {
            assert_eq!(Uuid::parse(s).unwrap().to_string(), s);
        }
        let mut bytes = [0u8; 16];
        bytes[..2].copy_from_slice(&[0x2a, 0x00]);
        assert_eq!(uuid_from(&bytes, 2), Uuid::from_u16(0x2a00));
        assert_eq!(uuid_from(&bytes, 99).as_bytes().len(), 16);
    }
}
