// SPDX-License-Identifier: BSD-2-Clause
// Tests that need no Bluetooth: the structures are C's, and calls that cannot work say why.
use btshare::ffi::*;
use std::mem::{offset_of, size_of};

fn ours() -> Vec<(&'static str, usize, Vec<(&'static str, usize)>)> {
    macro_rules! s {
        ($t:ident, $($f:ident),*) => { (stringify!($t), size_of::<$t>(), vec![$((stringify!($f), offset_of!($t, $f))),*]) };
    }
    vec![
        s!(bts_gattc_chrc, handle, properties, uuid, uuid_len, service, service_len, service_handle),
        s!(bts_gattc_desc, handle, characteristic, uuid, uuid_len),
        s!(bts_gatt_target, address, random, security, pair, connected, disconnected, notified, user),
        s!(bts_events, adapter, link),
        s!(bts_config, name, adapter, events, user, run_dir, key_dir),
        s!(bts_advert, data, data_len, scan_rsp, scan_rsp_len, connectable, discoverable, min_ms, max_ms),
        s!(bts_found, address, random, rssi, connectable, data, data_len),
        s!(bts_scan, active, ad_type, value, value_len, repeat_ms, found),
        s!(bts_peer, address, random),
        s!(bts_listen, transport, number, security, accepted, service_uuid, service_uuid_len, service_name),
        s!(bts_pairing, seconds, allow, paired, discoverable, store),
        s!(bts_chrc, uuid, uuid_len, properties, encrypted),
        s!(bts_gatt, uuid, uuid_len, chrcs, n_chrcs, read, write, subscribed),
        s!(bts_spec, kind, u, notice, user),
        s!(bts_target, address, random, transport, number, security, pair, done, user),
    ]
}

#[test]
fn structures_are_as_in_c() {
    let Ok(tool) = std::env::var("BTSHARE_ABI_TOOL") else {
        eprintln!("BTSHARE_ABI_TOOL is not set: skipped (make check-rust sets it)");
        return;
    };
    let out = std::process::Command::new(tool).output().expect("the layout tool runs");
    let text = String::from_utf8(out.stdout).unwrap();
    let mut seen = 0;
    for line in text.lines() {
        let mut words = line.split_whitespace();
        let (name, size) = (words.next().unwrap(), words.next().unwrap().parse::<usize>().unwrap());
        if name == "abi" {
            assert_eq!(size as i32, BTS_ABI);
            assert_eq!(unsafe { bts_abi() }, BTS_ABI);
            continue;
        }
        let (_, our_size, our_fields) = ours().into_iter().find(|s| s.0 == name).unwrap_or_else(|| panic!("{name} is not described in ffi.rs"));
        assert_eq!(size, our_size, "{name}");
        let theirs: Vec<(String, usize)> = words.map(|w| { let (f, o) = w.split_once('=').unwrap(); (f.to_string(), o.parse().unwrap()) }).collect();
        let mine: Vec<(String, usize)> = our_fields.iter().map(|(f, o)| (f.to_string(), *o)).collect();
        assert_eq!(theirs, mine, "{name}");
        seen += 1;
    }
    assert_eq!(seen, ours().len());
}

#[test]
fn a_join_that_cannot_work_says_why() {
    let e = btshare::Adapter::join(btshare::Config { name: "not a name", ..Default::default() }).err().expect("refused");
    assert_eq!(e.errno, 22);
    assert!(!e.why.is_empty());
    assert!(btshare::Adapter::join(btshare::Config { name: "test", adapter: Some("hci250"), ..Default::default() }).is_err());
}

#[test]
fn uuids_and_names() {
    assert!(btshare::Uuid::parse("6e400001-b5a3-f393-e0a9-e50e24dcca9e").is_some());
    assert!(btshare::Uuid::parse("abc").is_none());
    let d = btshare::Device { address: String::new(), random: false, rssi: 0, connectable: true, data: [&[2u8, 1, 6, 6, 9][..], b"box-7"].concat() };
    assert_eq!(d.name().as_deref(), Some("box-7"));
}

#[test]
fn what_a_remote_characteristic_can_do() {
    let c = |properties| btshare::RemoteCharacteristic {
        handle: 3,
        properties,
        uuid: btshare::Uuid::from_u16(0x2a00),
        service_uuid: btshare::Uuid::from_u16(0x1800),
        service_handle: 1,
    };
    assert!(c(0x02).readable() && !c(0x02).writable() && !c(0x02).notifies());
    assert!(c(0x08).writable() && !c(0x08).writable_without_answer());
    assert!(c(0x04).writable_without_answer() && !c(0x04).writable());
    assert!(c(0x10).notifies() && c(0x20).notifies());
    assert_eq!(c(0).uuid.to_string(), "2a00");
}

#[test]
fn gatt_errors_say_what_happened() {
    assert_eq!(btshare::GattError::Device(5).to_string(), "the device refused, with error 0x05");
    assert!(!btshare::GattError::Disconnected.to_string().is_empty());
}
