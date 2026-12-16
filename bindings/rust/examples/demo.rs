// SPDX-License-Identifier: BSD-2-Clause
// A program that uses every part of the crate: it scans, advertises, listens and sends back what
// it gets, offers a GATT service, and with an address pairs with that device and connects to it.
// Needs root, or btshare's helper.
//
//   demo ADAPTER [DEVICE PSM]
use std::cell::RefCell;
use std::collections::BTreeMap;
use std::fs::File;
use std::io::{Read, Write};
use std::rc::Rc;
use std::time::{Duration, Instant};

use btshare::{Adapter, Advert, Characteristic, Config, Listen, Scan, Target, Uuid};

fn main() -> Result<(), btshare::Error> {
    let args: Vec<String> = std::env::args().collect();
    if args.len() < 2 {
        eprintln!("usage: demo ADAPTER [DEVICE PSM]");
        std::process::exit(2);
    }
    let bt = Adapter::join(Config { name: "rustdemo", adapter: Some(&args[1]), ..Default::default() })?;
    println!("joined {} hci{}, keys for {} devices", bt.address(), bt.index(), bt.keys());
    if let Err(e) = Adapter::join(Config { name: "rustdemo", adapter: Some(&args[1]), ..Default::default() }) {
        println!("a second join under the same name: {e}");
    }

    let names = Rc::new(RefCell::new(BTreeMap::new()));
    {
        let seen = names.clone();
        let _scan = bt.scan(Scan { active: true, service: Uuid::parse("6e400001-b5a3-f393-e0a9-e50e24dcca9e"), ..Default::default() }, move |d| {
            let mut seen = seen.borrow_mut();
            if d.name().is_some() || !seen.contains_key(&d.address) {
                seen.insert(d.address.clone(), d.name().unwrap_or_default());
            }
        })?;
        bt.run(Some(Duration::from_secs(6)), || false)?;
    } // the scan is dropped, and with that removed
    println!("scan found: {:?}", names.borrow());

    if args.len() >= 4 {
        let psm = u32::from_str_radix(args[3].trim_start_matches("0x"), 16).unwrap_or(0);
        match bt.connect_wait(Target { address: &args[2], number: psm, encrypted: true, pair: true, ..Default::default() }, Duration::from_secs(60)) {
            Err(e) => println!("connect: {e}"),
            Ok(fd) => {
                let mut ch = File::from(fd);
                std::thread::sleep(Duration::from_millis(500));
                let _ = ch.write(b"\r");
                let mut buf = [0u8; 400];
                let mut n = 0;
                for _ in 0..40 {
                    match ch.read(&mut buf) {
                        Ok(got) => { n = got; break }
                        Err(_) => std::thread::sleep(Duration::from_millis(100)), // the channel does not block
                    }
                }
                println!("the device says: {:?}", String::from_utf8_lossy(&buf[..n]));
                println!("forget: {:?}", bt.forget(&args[2]).map_err(|e| e.why));
            }
        }
        return Ok(());
    }

    let advert = bt.advertise(Advert { name: "share-rust", connectable: true, min_ms: 100, max_ms: 150, ..Default::default() })?;
    advert.on_state(|s| println!("advertisement: {s}"));
    let channels: Rc<RefCell<Vec<File>>> = Rc::new(RefCell::new(Vec::new()));
    let accepted = channels.clone();
    let listener = bt.listen(Listen::default(), move |fd, peer| {
        println!("connection from {peer}");
        accepted.borrow_mut().push(File::from(fd));
    })?;
    println!("listening on PSM {:#x}", listener.number());

    let value = Rc::new(RefCell::new(b"hello from rust".to_vec()));
    let subscribed = Rc::new(RefCell::new(false));
    let (v1, v2, s1) = (value.clone(), value.clone(), subscribed.clone());
    let service = bt.gatt_service(&Uuid::from_u16(0xff40), vec![
        Characteristic {
            uuid: Uuid::from_u16(0xff41),
            read: Some(Box::new(move |_| Some(v1.borrow().clone()))),
            write: Some(Box::new(move |_, d| { *v2.borrow_mut() = d.to_vec(); true })),
            notify: false, subscribed: None, encrypted: false,
        },
        Characteristic {
            uuid: Uuid::from_u16(0xff42), read: None, write: None, notify: true,
            subscribed: Some(Box::new(move |_, on| *s1.borrow_mut() = on)), encrypted: false,
        },
    ])?;
    let (end, mut n) = (Instant::now() + Duration::from_secs(25), 0);
    while Instant::now() < end {
        bt.run(Some(Duration::from_millis(500)), || false)?;
        if *subscribed.borrow() {
            n += 1;
            service.notify(1, format!("rust {n}").as_bytes())?;
        }
        // what a connection sent goes back to it; a channel that has nothing yet says so (it does not block)
        channels.borrow_mut().retain_mut(|ch| {
            let mut buf = [0u8; 400];
            match ch.read(&mut buf) {
                Ok(0) => false,
                Ok(got) => { let _ = ch.write(&[b"rust says: ", &buf[..got]].concat()); true }
                Err(e) => e.kind() == std::io::ErrorKind::WouldBlock,
            }
        });
    }
    println!("the value here is now {:?}", String::from_utf8_lossy(&value.borrow()));
    Ok(())
}
