// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/*!
 * @brief One concept: subscribing is a write. A consumer writes a SUBSCRIBER into the
 * producer's `:subscribers[]`. The record names no target, so the producer takes the
 * request's return address, and each later delivery arrives as an ordinary FWD{WRITE}
 * addressed to it (RFC-0004 §C/§D, RFC-0021 Amendment 2).
 *
 * Run: `cargo run --example fwd_subscribe` (from `rust/`).
 */

use libtracer::fwd::{fwd_dst_path, fwd_op};
use libtracer::structured::{subscriber_target, subscriber_to_writer, DeliveryPolicy};
use libtracer::{decode_fwd, encode_fwd_bytes, value_u32, FieldSel, FwdRequest};

fn main() {
    // Consumer -> producer: WRITE /sensor/temp:subscribers[] <- SUBSCRIBER{}, src=/client.
    let mut req = FwdRequest::new(fwd_op::WRITE, &["sensor", "temp"], &["client"]);
    req.field = Some(FieldSel::Str(":subscribers[]"));
    req.payload = Some(subscriber_to_writer(DeliveryPolicy::default()));
    let frame = encode_fwd_bytes(&req).unwrap();
    println!("subscribe ({} bytes): {:02x?}", frame.len(), frame);

    // The producer sees a field-write whose record names no target: it means the writer.
    let seen = decode_fwd(&frame).unwrap();
    assert!(seen.field.is_some(), "a subscribe is addressed to a field");
    let record = seen.payload.as_ref().unwrap();
    assert!(subscriber_target(record).unwrap().is_none());
    println!("no target: the producer delivers to the return address, /client");

    // Producer -> consumer: a delivery is a WRITE of the new VALUE to that address.
    let mut push = FwdRequest::new(fwd_op::WRITE, &["client"], &["sensor", "temp"]);
    push.payload = Some(value_u32(21_750));
    let delivery = decode_fwd(&encode_fwd_bytes(&push).unwrap()).unwrap();
    assert_eq!(delivery.op, fwd_op::WRITE);
    assert_eq!(fwd_dst_path(&delivery).unwrap(), "/client");
    assert_eq!(delivery.payload.unwrap().payload_uint(), 21_750);
    println!("delivery: WRITE /client <- 21750");
}
