// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/*!
 * @brief One concept: subscribing is a write. A consumer writes a SUBSCRIBER into the
 * producer's `:subscribers[]`. The record names no target, so the producer takes the
 * request's return address less its reply token, and each later delivery arrives there as an
 * ordinary FWD{WRITE} with an empty `src` (RFC-0004 §C/§D, RFC-0021 Amendments 2 and 4).
 *
 * Run: `cargo run --example fwd_subscribe` (from `rust/`).
 */

use libtracer::fwd::{fwd_dst_path, fwd_op, fwd_src_path};
use libtracer::structured::{subscriber_target, subscriber_to_writer, DeliveryPolicy};
use libtracer::{decode_fwd, encode_fwd_bytes, reply_token, value_u32, FieldSel, FwdRequest};

fn main() {
    // Consumer -> producer: WRITE /sensor/temp:subscribers[] <- SUBSCRIBER{}. The `src` is the
    // consumer's reply path, /client then the token it minted, so the ack can be matched.
    let mut req = FwdRequest::new(fwd_op::WRITE, &["sensor", "temp"], &["client"]);
    req.token = Some("~o00000001000000000001");
    req.field = Some(FieldSel::Str(":subscribers[]"));
    req.payload = Some(subscriber_to_writer(DeliveryPolicy::default()));
    let frame = encode_fwd_bytes(&req).unwrap();
    println!("subscribe ({} bytes): {:02x?}", frame.len(), frame);

    // The producer sees a field-write whose record names no target: it means the writer. The
    // composed target is the return address minus only its last, reserved `~o` segment; the
    // ack (a reply write carrying the entry's identity) goes to the full `src`, token included.
    let seen = decode_fwd(&frame).unwrap();
    assert!(seen.field.is_some(), "a subscribe is addressed to a field");
    let record = seen.payload.as_ref().unwrap();
    assert!(subscriber_target(record).unwrap().is_none());
    let token = reply_token(&seen.src).expect("the subscribe wants an ack");
    let mut target = seen.src.clone();
    target
        .payload
        .truncate(target.payload.len() - 1 - token.len());
    assert_eq!(fwd_src_path(&seen).unwrap(), format!("/client/{token}"));
    println!("no target: the producer delivers to /client; the ack goes to /client/{token}");

    // Producer -> consumer: a delivery is a WRITE of the new VALUE to that target, with an
    // empty `src`: it asks for no reply.
    let mut push = FwdRequest::new(fwd_op::WRITE, &["client"], &[]);
    push.payload = Some(value_u32(21_750));
    let delivery = decode_fwd(&encode_fwd_bytes(&push).unwrap()).unwrap();
    assert_eq!(delivery.op, fwd_op::WRITE);
    assert_eq!(delivery.dst, target);
    assert_eq!(fwd_dst_path(&delivery).unwrap(), "/client");
    assert!(
        delivery.src.payload.is_empty(),
        "a delivery is not acknowledged"
    );
    assert_eq!(delivery.payload.unwrap().payload_uint(), 21_750);
    println!("delivery: WRITE /client <- 21750, src empty");
}
