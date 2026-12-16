// SPDX-License-Identifier: BSD-2-Clause
//! The C library's own interface (include/btshare.h), as Rust sees it. Use the crate's safe
//! types instead. tests/layout.rs checks these structures against what the C compiler says.
#![allow(non_camel_case_types)]

use std::ffi::{c_char, c_int, c_uint, c_void};

pub const BTS_ABI: c_int = 0;
pub const BTS_ADVERT: c_int = 1;
pub const BTS_SCAN: c_int = 2;
pub const BTS_LISTEN: c_int = 3;
pub const BTS_PAIRING: c_int = 4;
pub const BTS_GATT_SERVICE: c_int = 5;

#[repr(C)]
pub struct bts {
    _private: [u8; 0],
}

#[repr(C)]
pub struct bts_item {
    _private: [u8; 0],
}

#[repr(C)]
pub struct bts_events {
    pub adapter: Option<unsafe extern "C" fn(*mut bts, c_int, *mut c_void)>,
    pub link: Option<unsafe extern "C" fn(*mut bts, *const bts_peer, c_int, *mut c_void)>,
}

#[repr(C)]
pub struct bts_config {
    pub name: *const c_char,
    pub adapter: *const c_char,
    pub events: *const bts_events,
    pub user: *mut c_void,
    pub run_dir: *const c_char,
    pub key_dir: *const c_char,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct bts_advert {
    pub data: *const c_void,
    pub data_len: c_uint,
    pub scan_rsp: *const c_void,
    pub scan_rsp_len: c_uint,
    pub connectable: c_int,
    pub discoverable: c_int,
    pub min_ms: c_uint,
    pub max_ms: c_uint,
}

#[repr(C)]
pub struct bts_found {
    pub address: *const c_char,
    pub random: c_int,
    pub rssi: c_int,
    pub connectable: c_int,
    pub data: *const u8,
    pub data_len: c_uint,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct bts_scan {
    pub active: c_int,
    pub ad_type: u8,
    pub value: *const c_void,
    pub value_len: c_uint,
    pub repeat_ms: c_uint,
    pub found: Option<unsafe extern "C" fn(*mut bts_item, *const bts_found, *mut c_void)>,
}

#[repr(C)]
pub struct bts_peer {
    pub address: *const c_char,
    pub random: c_int,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct bts_listen {
    pub transport: c_int,
    pub number: c_uint,
    pub security: c_int,
    pub accepted: Option<unsafe extern "C" fn(*mut bts_item, c_int, *const bts_peer, *mut c_void)>,
    pub service_uuid: *const u8,
    pub service_uuid_len: c_uint,
    pub service_name: *const c_char,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct bts_pairing {
    pub seconds: c_uint,
    pub allow: Option<unsafe extern "C" fn(*mut bts_item, *const bts_peer, *mut c_void) -> c_int>,
    pub paired: Option<unsafe extern "C" fn(*mut bts_item, *const bts_peer, c_int, *mut c_void)>,
    pub discoverable: c_int,
    pub store: Option<unsafe extern "C" fn(*mut bts_item, *const c_void, *mut c_void) -> c_int>,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct bts_chrc {
    pub uuid: *const u8,
    pub uuid_len: c_uint,
    pub properties: c_uint,
    pub encrypted: c_int,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct bts_gatt {
    pub uuid: *const u8,
    pub uuid_len: c_uint,
    pub chrcs: *const bts_chrc,
    pub n_chrcs: c_uint,
    pub read: Option<unsafe extern "C" fn(*mut bts_item, c_uint, *const bts_peer, *mut u8, *mut c_void) -> c_int>,
    pub write: Option<unsafe extern "C" fn(*mut bts_item, c_uint, *const bts_peer, *const u8, c_uint, *mut c_void) -> c_int>,
    pub subscribed: Option<unsafe extern "C" fn(*mut bts_item, c_uint, *const bts_peer, c_int, *mut c_void)>,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub union bts_spec_u {
    pub advert: bts_advert,
    pub scan: bts_scan,
    pub listen: bts_listen,
    pub pairing: bts_pairing,
    pub gatt: bts_gatt,
}

#[repr(C)]
pub struct bts_spec {
    pub kind: c_int,
    pub u: bts_spec_u,
    pub notice: Option<unsafe extern "C" fn(*mut bts_item, c_int, *mut c_void)>,
    pub user: *mut c_void,
}

impl bts_spec {
    pub fn new(kind: c_int, u: bts_spec_u) -> bts_spec {
        // the union's largest member may be another than the one given: the rest is zero, as in C
        let mut spec: bts_spec = unsafe { std::mem::zeroed() };
        spec.kind = kind;
        unsafe { std::ptr::copy_nonoverlapping(&u as *const bts_spec_u as *const u8, &mut spec.u as *mut bts_spec_u as *mut u8, kind_size(kind)) };
        spec
    }
}

fn kind_size(kind: c_int) -> usize {
    match kind {
        BTS_ADVERT => std::mem::size_of::<bts_advert>(),
        BTS_SCAN => std::mem::size_of::<bts_scan>(),
        BTS_LISTEN => std::mem::size_of::<bts_listen>(),
        BTS_PAIRING => std::mem::size_of::<bts_pairing>(),
        _ => std::mem::size_of::<bts_gatt>(),
    }
}

#[repr(C)]
pub struct bts_target {
    pub address: *const c_char,
    pub random: c_int,
    pub transport: c_int,
    pub number: c_uint,
    pub security: c_int,
    pub pair: c_int,
    pub done: Option<unsafe extern "C" fn(*mut bts, c_int, *mut c_void)>,
    pub user: *mut c_void,
}

/// A characteristic of another device, from the GATT client.
#[repr(C)]
pub struct bts_gattc_chrc {
    pub handle: c_uint,
    pub properties: c_uint,
    pub uuid: [u8; 16],
    pub uuid_len: c_uint,
    pub service: [u8; 16],
    pub service_len: c_uint,
    pub service_handle: c_uint,
}

#[repr(C)]
pub struct bts_gattc {
    _private: [u8; 0],
}

#[repr(C)]
pub struct bts_gatt_target {
    pub address: *const c_char,
    pub random: c_int,
    pub security: c_int,
    pub pair: c_int,
    pub connected: Option<unsafe extern "C" fn(*mut bts, *mut bts_gattc, *mut c_void)>,
    pub disconnected: Option<unsafe extern "C" fn(*mut bts_gattc, *mut c_void)>,
    pub notified: Option<unsafe extern "C" fn(*mut bts_gattc, c_uint, *const u8, c_uint, *mut c_void)>,
    pub user: *mut c_void,
}

/// A descriptor of one of another device's characteristics.
#[repr(C)]
pub struct bts_gattc_desc {
    pub handle: c_uint,
    pub characteristic: c_uint,
    pub uuid: [u8; 16],
    pub uuid_len: c_uint,
}

pub type bts_gattc_read_done = unsafe extern "C" fn(*mut bts_gattc, c_int, *const u8, c_uint, *mut c_void);
pub type bts_gattc_done = unsafe extern "C" fn(*mut bts_gattc, c_int, *mut c_void);

#[repr(C)]
pub struct pollfd {
    pub fd: c_int,
    pub events: i16,
    pub revents: i16,
}

extern "C" {
    pub fn bts_abi() -> c_int;
    pub fn bts_join(config: *const bts_config) -> *mut bts;
    pub fn bts_leave(b: *mut bts);
    pub fn bts_fd(b: *mut bts) -> c_int;
    pub fn bts_dispatch(b: *mut bts) -> c_int;
    pub fn bts_add(b: *mut bts, spec: *const bts_spec) -> *mut bts_item;
    pub fn bts_remove(item: *mut bts_item);
    pub fn bts_state(item: *const bts_item) -> c_int;
    pub fn bts_number(item: *const bts_item) -> c_uint;
    pub fn bts_notify(item: *mut bts_item, chrc: c_uint, data: *const c_void, len: c_uint) -> c_int;
    pub fn bts_connect(b: *mut bts, target: *const bts_target) -> c_int;
    pub fn bts_gatt_connect(b: *mut bts, target: *const bts_gatt_target) -> c_int;
    pub fn bts_gattc_table(g: *const bts_gattc, chrcs: *mut *const bts_gattc_chrc) -> c_uint;
    pub fn bts_gattc_descriptors(g: *const bts_gattc, descs: *mut *const bts_gattc_desc) -> c_uint;
    pub fn bts_gattc_mtu(g: *const bts_gattc) -> c_uint;
    pub fn bts_gattc_read(g: *mut bts_gattc, handle: c_uint, done: Option<bts_gattc_read_done>, user: *mut c_void) -> c_int;
    pub fn bts_gattc_write(g: *mut bts_gattc, handle: c_uint, data: *const c_void, len: c_uint, with_answer: c_int, done: Option<bts_gattc_done>, user: *mut c_void) -> c_int;
    pub fn bts_gattc_subscribe(g: *mut bts_gattc, handle: c_uint, on: c_int, done: Option<bts_gattc_done>, user: *mut c_void) -> c_int;
    pub fn bts_gattc_close(g: *mut bts_gattc);
    pub fn bts_disconnect(b: *mut bts, fd: c_int);
    // src/errno.c: errno values, which differ between kinds of machine
    pub fn btshare_rs_enotconn() -> c_int;
    pub fn btshare_rs_etimedout() -> c_int;
    pub fn bts_forget(b: *mut bts, address: *const c_char) -> c_int;
    pub fn bts_adapter(b: *const bts) -> *const c_char;
    pub fn bts_index(b: *const bts) -> c_int;
    pub fn bts_keys(b: *const bts) -> c_int;
    pub fn bts_why() -> *const c_char;
    pub fn poll(fds: *mut pollfd, n: std::ffi::c_ulong, timeout: c_int) -> c_int;
}
