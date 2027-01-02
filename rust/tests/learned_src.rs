// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
/*!
 * @brief #2245 — the codec parses a learned chain (RFC-0029 §6.2 / §7.1).
 *
 * A PAIR is an escape record inside a `PATH` body: `00 16 08` + u32 index + u32 generation,
 * 11 bytes. A reply write's `0x15` chain and a forwarded subscribe's `0x15` reverse list carry
 * them (RFC-0030 §8.7), so no body is a multiple of 8 any more and none may be refused by the
 * retired RFC-0024 fixed-stride rule, which now applies to `0x14` alone.
 */
use libtracer::fwd::fwd_op;
use libtracer::path::path_to_tlv;
use libtracer::{
    decode, decode_fwd, empty_path, encode, is_path_ref_type, reply_path, reply_token, type_code,
    value_u32, value_u8, BuildError, Opt, Tlv,
};

/** @brief One PAIR record: escape kind 0x16, 8-byte body (u32 index, u32 generation) LE. */
fn pair(index: u32, gen: u32) -> Vec<u8> {
    let mut out = vec![0x00, 0x16, 0x08];
    out.extend_from_slice(&index.to_le_bytes());
    out.extend_from_slice(&gen.to_le_bytes());
    out
}

fn opaque(type_code: u8, payload: Vec<u8>) -> Tlv {
    Tlv {
        type_code,
        opt: Opt::default(),
        payload,
        ..Tlv::default()
    }
}

fn fwd(children: Vec<Tlv>) -> Vec<u8> {
    encode(&Tlv {
        type_code: type_code::FWD,
        opt: Opt {
            pl: true,
            ..Opt::default()
        },
        children,
        ..Tlv::default()
    })
}

#[test]
fn only_0x14_keeps_the_fixed_stride_rule() {
    assert!(is_path_ref_type(type_code::PATH_REF));
    assert!(!is_path_ref_type(type_code::PATH_REF_REVERSE));
}

/**
 * @brief A reply write carries its learned chain in `0x15`, and a reader takes the child on
 * either side of the payload (reference/05 §`0x0F` §the reply): told by type, not position.
 */
#[test]
fn a_reply_write_carries_its_learned_chain_on_either_side_of_the_payload() {
    let mut chain = pair(7, 1);
    chain.extend(pair(3, 2)); // one relaying hop's PAIR, then the responder's seed
    let head = vec![
        value_u8(fwd_op::WRITE),
        reply_path(&["client"], "~oq1").unwrap(),
        empty_path(),
    ];
    let reverse = opaque(type_code::PATH_REF_REVERSE, chain.clone());
    for tail in [
        vec![reverse.clone(), value_u32(9)],
        vec![value_u32(9), reverse.clone()],
    ] {
        let mut children = head.clone();
        children.extend(tail);
        let bytes = fwd(children);
        assert!(!bytes.is_empty());
        let parsed = decode_fwd(&bytes).expect("a PAIR chain is a PATH body like any other");
        assert_eq!(parsed.op, fwd_op::WRITE);
        assert_eq!(reply_token(&parsed.dst), Some("~oq1"));
        assert!(parsed.src.payload.is_empty());
        assert_eq!(parsed.reverse.map(|r| r.payload), Some(chain.clone()));
        assert_eq!(parsed.payload.map(|p| p.payload_uint()), Some(9));
    }
}

/**
 * @brief At most one payload and one `0x15` child follow `src` (RFC-0030 §8.2, §8.6): a frame
 * with two of either is refused, never read as its first one.
 */
#[test]
fn a_second_payload_or_a_second_chain_is_refused() {
    let head = || {
        vec![
            value_u8(fwd_op::WRITE),
            reply_path(&["client"], "~oq1").unwrap(),
            empty_path(),
        ]
    };
    let reverse = opaque(type_code::PATH_REF_REVERSE, pair(7, 1));
    let error = libtracer::error_code(libtracer::ErrCode::PathNotFound, None);
    let mut two_payloads = head();
    two_payloads.extend([reverse.clone(), error, value_u32(9)]);
    let mut two_chains = head();
    two_chains.extend([reverse.clone(), value_u32(9), reverse.clone()]);
    for children in [two_payloads, two_chains] {
        let bytes = fwd(children);
        assert!(decode(&bytes).is_ok(), "the codec carries it");
        assert_eq!(decode_fwd(&bytes), Err(BuildError::TypeMismatch));
    }
}

/** @brief The token is the LAST record only: a PAIR after it, or a `~o` earlier, is no token. */
#[test]
fn the_reply_token_is_the_last_literal_record() {
    let parse = |dst: Vec<u8>| {
        decode_fwd(&fwd(vec![
            value_u8(fwd_op::WRITE),
            opaque(type_code::PATH, dst),
            empty_path(),
        ]))
        .unwrap()
    };
    let token = reply_path(&[], "~oq1").unwrap().payload;
    let mut pair_then_token = pair(7, 1);
    pair_then_token.extend(&token);
    assert_eq!(
        reply_token(&parse(pair_then_token).dst).map(String::from),
        Some("~oq1".into())
    );
    let mut token_then_pair = token.clone();
    token_then_pair.extend(pair(7, 1));
    assert_eq!(reply_token(&parse(token_then_pair).dst), None);
    let mut token_then_name = token;
    token_then_name.extend([1, b'x']);
    assert_eq!(reply_token(&parse(token_then_name).dst), None);
    assert_eq!(reply_token(&parse(vec![2, b'~', b'x']).dst), None);
}

#[test]
fn a_forwarded_subscribe_carries_its_reverse_list_with_no_flag() {
    let mut rev = pair(5, 9); // 11 B: not a multiple of 8
    rev.push(2);
    rev.extend_from_slice(b"up"); // a hop without a PAIR adds its NAME run
    let bytes = fwd(vec![
        value_u8(fwd_op::WRITE),
        path_to_tlv("/sensor").unwrap(),
        path_to_tlv("/client/sub1").unwrap(),
        value_u8(0x2a),
        opaque(type_code::PATH_REF_REVERSE, rev.clone()),
    ]);
    assert!(
        decode(&bytes).is_ok(),
        "an 11-byte-stride 0x15 body decodes"
    );
    let parsed = decode_fwd(&bytes).unwrap();
    assert_eq!(parsed.op, fwd_op::WRITE, "a bare WRITE: bit 7 is never set");
    assert_eq!(parsed.reverse.map(|r| r.payload), Some(rev));
    assert!(parsed.payload.is_some());
}

#[test]
fn a_retired_path_ref_dst_is_refused() {
    let bytes = fwd(vec![
        value_u8(fwd_op::READ),
        opaque(type_code::PATH_REF, vec![0; 8]),
        path_to_tlv("/client/q1").unwrap(),
    ]);
    assert!(decode_fwd(&bytes).is_err());
}
