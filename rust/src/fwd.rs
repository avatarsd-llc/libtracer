// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/*!
 * @brief FWD remote-operation envelope — FWD TLV (`0x0F`) build/parse (Unit 4).
 *
 * The source-routed remote-operation frame (RFC-0004 §B, RFC-0030 §8). Mirrors
 * `typescript/packages/client/src/fwd.ts` and the terminus resolver of
 * `cpp/core/src/op_resolve.cpp`. A request is
 * `FWD{ op, dst, FIELD?, src, payload?, PATH_REF_REVERSE? }` with `op` `READ` or `WRITE`.
 * Its `src` is the requester's reply path (its reply endpoint's route and one `~o` token) when
 * it wants a reply, and the empty `PATH` when it does not.
 *
 * The reply is an ordinary `WRITE` (RFC-0030 §8.3):
 * `FWD{ op=WRITE, dst=<request src>, src=<empty>, PATH_REF_REVERSE, <payload> }`, built by
 * [`encode_reply`]. The requester correlates it by the token that ends its `dst`
 * (`reply_token(&parsed.dst)`) and reads the outcome from its payload: a top-level `ERROR`, or the result.
 *
 * Vector-pinned: every vector under `fwd/`.
 */

use alloc::string::String;
use alloc::vec::Vec;

use crate::error_registry::ErrCode;
use crate::field::{field_tlv, parse_field, FieldLevel};
use crate::path::path_to_tlv;
use crate::tlv_builders::{
    empty_path, path as build_path, reply_path, segment_spelling, value_u8, BuildError,
    REPLY_TOKEN_PREFIX,
};
use crate::{type_code, Opt, Tlv};

/**
 * @brief FWD `op` discriminant (RFC-0004 §B — the first child, a VALUE u8).
 *
 * `2` (was `AWAIT`) and `3` (was `REPLY`) are retired (RFC-0030 §10.1) and have no constant.
 * [`parse_fwd_tlv`] still reads them, because a hop carries a frame whatever its `op`. A
 * terminus answers `op = 2` with a non-empty `src` by a reply write carrying
 * `ERROR{tr::schema::type_mismatch}` ([`encode_reply`]), and drops it with an empty `src`; any
 * node drops `op = 3` and counts it malformed (`malformed_rx`).
 */
pub mod fwd_op {
    /** @brief Read a vertex's last-known value. */
    pub const READ: u8 = 0;
    /**
     * @brief Write a value / field (subscribe is a `:subscribers[]` field-write). A reply is a
     * write too (RFC-0030 §8.3).
     */
    pub const WRITE: u8 = 1;

    /**
     * @brief The opcode field of the `op` byte — bits 5-0.
     *
     * Bits 7-6 are reserved: no binding sets them, a forwarder routes on the masked opcode,
     * and the terminus refuses a set bit (#2245).
     */
    pub const OPCODE_MASK: u8 = 0x3F;
}

/**
 * @brief The registered wire ERROR code of a `tr::…` path, or 0 when unregistered.
 * The FWD error-path table is [`ErrCode`] itself (RFC-0002 §D).
 */
pub fn fwd_error_code_for_path(path: &str) -> u16 {
    ErrCode::from_path(path).map(ErrCode::code).unwrap_or(0)
}

/** @brief The canonical `tr::…` path of a registered wire ERROR code, or `None`. */
pub fn fwd_error_path(code: u16) -> Option<&'static str> {
    ErrCode::from_code(code).map(ErrCode::path)
}

/* -------------------------------------------------------------- FWD request --- */

/** @brief A `:field` selector for a FWD request: a raw string (parsed) or pre-built levels. */
pub enum FieldSel<'a> {
    /** @brief A `:field` selector string (see [`parse_field`]). */
    Str(&'a str),
    /** @brief Pre-parsed selector levels. */
    Levels(Vec<FieldLevel>),
}

/** @brief A request to build a FWD frame. */
pub struct FwdRequest<'a> {
    /** @brief The operation (a [`fwd_op`] value). */
    pub op: u8,
    /** @brief Forward route: the unresolved destination path segments (the PATH `dst`). */
    pub dst: &'a [&'a str],
    /**
     * @brief The `src` route. A requester that wants a reply gives its reply endpoint's segments
     * here and sets [`Self::token`], which is appended last (RFC-0030 §8.2). Empty with no token,
     * `src` is the empty `PATH`: no reply (§8.5). Non-empty with no token, it is not a
     * requester's seed but a route as a hop has accumulated it, which is how the request vectors
     * under `fwd/` (`fwd-read`, `fwd-src-accumulated`, …) spell theirs.
     */
    pub src: &'a [&'a str],
    /**
     * @brief The reply token the requester minted for this request, appended as the last `src`
     * segment ([`reply_path`]). It must begin `~o` (RFC-0030 §9.1).
     */
    pub token: Option<&'a str>,
    /** @brief Optional `:field` selector. */
    pub field: Option<FieldSel<'a>>,
    /**
     * @brief Optional payload node (a VALUE to WRITE, a SUBSCRIBER to subscribe). Embedded
     * verbatim.
     */
    pub payload: Option<Tlv>,
}

impl<'a> FwdRequest<'a> {
    /** @brief A minimal request: `op`, `dst`, `src`; all optional fields cleared. */
    pub fn new(op: u8, dst: &'a [&'a str], src: &'a [&'a str]) -> FwdRequest<'a> {
        FwdRequest {
            op,
            dst,
            src,
            token: None,
            field: None,
            payload: None,
        }
    }
}

fn field_node(sel: &FieldSel) -> Result<Tlv, BuildError> {
    match sel {
        FieldSel::Str(s) => field_tlv(&parse_field(s)?),
        FieldSel::Levels(l) => field_tlv(l),
    }
}

fn fwd_node(children: Vec<Tlv>) -> Tlv {
    Tlv {
        type_code: type_code::FWD,
        opt: Opt::structured(),
        payload: Vec::new(),
        children,
        trailer: None,
    }
}

/**
 * @brief Build a FWD TLV node (`type=0x0F`, `PL=1`) — the remote-operation request.
 * Children in the normative order: `op`, `dst`, `FIELD?`, `src`, `payload?`.
 * Vector-pinned: `fwd-read`, `fwd-write-value`, `fwd-write-subscriber-field`,
 * `fwd-routed-mount-residual`, `fwd-routed-two-mount`, `fwd-src-accumulated`,
 * `fwd-wildcard-reject`, `write-error-value-refused`, `empty-src-preserved-across-hop`.
 *
 * # Errors
 * Any error from building the `dst`/`src` PATHs or the FIELD selector.
 */
pub fn encode_fwd(req: &FwdRequest) -> Result<Tlv, BuildError> {
    let mut children = alloc::vec![value_u8(req.op), build_path(req.dst)?];
    if let Some(sel) = &req.field {
        children.push(field_node(sel)?);
    }
    children.push(match req.token {
        Some(token) => reply_path(req.src, token)?,
        None if req.src.is_empty() => empty_path(),
        None => build_path(req.src)?,
    });
    children.extend(req.payload.clone());
    Ok(fwd_node(children))
}

/**
 * @brief Build a reply write (RFC-0030 §8.3): `FWD{ op=WRITE, dst, src=<empty>,
 * PATH_REF_REVERSE{seed}, payload }`.
 *
 * - @p dst is the request's `src` as the responder received it, stamped with its arrival door
 *   (§8.4). It ends in the requester's token.
 * - @p seed is a `PATH` holding the responder's element for the vertex it applied the request
 *   to: its PAIR, or the residual `dst` NAMEs when it issues none (§8.7). It becomes the body of
 *   the `0x15` child, which every node on the way back grows at its front.
 * - @p payload is the outcome (§8.6): a top-level `ERROR`, the value a `READ` read, the empty
 *   `STATUS` a `WRITE` answers, or a `:subscribers[]` entry identity.
 *
 * The `0x15` child rides before the payload, as the reference terminus puts it; a reader accepts
 * it on either side (reference/05 §`0x0F` §the reply). Vector-pinned: `fwd-reply-result`,
 * `fwd-reply-error`, `subscriber/append-returns-identity` and the `answer` of
 * `fwd/op-await-retired` (the retired-`AWAIT` answer).
 *
 * # Errors
 * [`BuildError::TypeMismatch`] if @p dst or @p seed is not a `PATH`, and
 * [`BuildError::EmptyPath`] if @p dst is empty: a request with an empty `src` gets no reply.
 */
pub fn encode_reply(dst: &Tlv, seed: &Tlv, payload: Tlv) -> Result<Tlv, BuildError> {
    if dst.type_code != type_code::PATH || seed.type_code != type_code::PATH {
        return Err(BuildError::TypeMismatch);
    }
    if dst.payload.is_empty() {
        return Err(BuildError::EmptyPath);
    }
    let reverse = Tlv {
        type_code: type_code::PATH_REF_REVERSE,
        opt: Opt::default(),
        payload: seed.payload.clone(),
        children: Vec::new(),
        trailer: None,
    };
    Ok(fwd_node(alloc::vec![
        value_u8(fwd_op::WRITE),
        dst.clone(),
        empty_path(),
        reverse,
        payload,
    ]))
}

/**
 * @brief Convenience: build a FWD frame directly to encoded bytes.
 *
 * # Errors
 * Any error from [`encode_fwd`], or [`BuildError::InvalidPathRef`] when the codec refused the
 * tree. [`FwdRequest::payload`] is a caller-supplied [`Tlv`] embedded verbatim, so a request
 * whose payload node is an ill-formed `PATH_REF` reaches [`crate::encode`]'s refusal — which
 * is an empty `Vec`, and this wrapper has a `Result`, so it says so rather than answering
 * `Ok` over a frame that is silently nothing.
 */
pub fn encode_fwd_bytes(req: &FwdRequest) -> Result<Vec<u8>, BuildError> {
    let bytes = crate::encode(&encode_fwd(req)?);
    if bytes.is_empty() {
        return Err(BuildError::InvalidPathRef);
    }
    Ok(bytes)
}

/* --------------------------------------------------------------- FWD parse --- */

/** @brief A parsed FWD frame (RFC-0004 §B head, then the payload and `0x15` by type). */
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ParsedFwd {
    /** @brief The operation, `op & 0x3F` (a [`fwd_op`] value, or a retired or unknown one). */
    pub op: u8,
    /** @brief The `dst` route child — a `PATH` (a `0x14 PATH_REF` is refused, RFC-0029 S1). */
    pub dst: Tlv,
    /** @brief The optional FIELD selector child. */
    pub field: Option<Tlv>,
    /**
     * @brief The `src` route child — a `PATH`: a request's reply path, or empty when it wants no
     * reply. A reply write's `src` is always empty (RFC-0030 §8.3).
     */
    pub src: Tlv,
    /** @brief The payload: the one child after `src` that is not the `0x15` chain. */
    pub payload: Option<Tlv>,
    /**
     * @brief The `PATH_REF_REVERSE` (`0x15`) chain back to the sender, a `PATH` body of PAIR and
     * NAME records, one per receiving node (RFC-0029 §7.1, RFC-0030 §8.4). A forwarded subscribe
     * carries it after its payload; a reply write carries it, seeded by the responder, with the
     * forward chain the requester learns from (§8.7).
     *
     * Identified by its TYPE, never by its position: a receiver accepts it before or after the
     * payload. A client never attaches one to a request it builds.
     */
    pub reverse: Option<Tlv>,
}

fn u8_of(t: &Tlv) -> u8 {
    t.payload.first().copied().unwrap_or(0)
}

/**
 * @brief Parse an already-decoded FWD [`Tlv`] (RFC-0004 §B).
 *
 * The head is positional: `op`, `dst`, `FIELD?`, `src`. What follows is read by type and
 * never by `op`, as every node stamps without reading `op` (RFC-0030 §8.4): at most one
 * `0x15` child, [`ParsedFwd::reverse`], and at most one other child, the payload, in either
 * order (RFC-0030 §8.2; a payload "is exactly one TLV", §8.6).
 *
 * # Errors
 * [`BuildError::TypeMismatch`] if the TLV is not a FWD, is missing a required
 * `op` / `dst` / `src` child, or carries a second payload or a second `0x15` child after
 * `src`. The retired `REPLY` layout, whose `kind` child precedes its payload, is one such
 * frame (vector `fwd/op-reply-retired`).
 */
pub fn parse_fwd_tlv(fwd: &Tlv) -> Result<ParsedFwd, BuildError> {
    if fwd.type_code != type_code::FWD {
        return Err(BuildError::TypeMismatch);
    }
    let ch = &fwd.children;
    let mut i = 0;
    if ch.get(i).map(|c| c.type_code) != Some(type_code::VALUE) {
        return Err(BuildError::TypeMismatch);
    }
    // The opcode is `op & 0x3F`, read the way a forwarder reads it (bits 7-6 reserved).
    let op = u8_of(&ch[i]) & fwd_op::OPCODE_MASK;
    i += 1;
    // One address form: a PATH, whose PAIR records a binding carries and never interprets.
    // A retired `0x14 PATH_REF` is not a PATH, so it is refused here like any other type.
    if ch.get(i).map(|c| c.type_code) != Some(type_code::PATH) {
        return Err(BuildError::TypeMismatch);
    }
    let dst = ch[i].clone();
    i += 1;
    let mut field = None;
    if ch.get(i).map(|c| c.type_code) == Some(type_code::FIELD) {
        field = Some(ch[i].clone());
        i += 1;
    }
    if ch.get(i).map(|c| c.type_code) != Some(type_code::PATH) {
        return Err(BuildError::TypeMismatch);
    }
    let src = ch[i].clone();
    let (reverse, payload): (Vec<&Tlv>, Vec<&Tlv>) = ch[i + 1..]
        .iter()
        .partition(|c| c.type_code == type_code::PATH_REF_REVERSE);
    if reverse.len() > 1 || payload.len() > 1 {
        return Err(BuildError::TypeMismatch);
    }
    Ok(ParsedFwd {
        op,
        dst,
        field,
        src,
        payload: payload.first().map(|c| (*c).clone()),
        reverse: reverse.first().map(|c| (*c).clone()),
    })
}

/**
 * @brief Decode a complete FWD frame's bytes into its parsed children.
 *
 * # Errors
 * [`BuildError::TypeMismatch`] if the frame is not a decodable FWD (a codec
 * fault surfaces as `TypeMismatch`; use [`crate::decode`] directly for the
 * underlying [`crate::Error`]).
 */
pub fn decode_fwd(bytes: &[u8]) -> Result<ParsedFwd, BuildError> {
    let tlv = crate::decode(bytes).map_err(|_| BuildError::TypeMismatch)?;
    parse_fwd_tlv(&tlv)
}

/**
 * @brief The `dst` route of a parsed FWD in string form.
 *
 * # Errors
 * A PATH-decode error.
 */
pub fn fwd_dst_path(fwd: &ParsedFwd) -> Result<String, BuildError> {
    crate::path::tlv_to_path(&fwd.dst)
}

/**
 * @brief The `src` (accumulated return route) of a parsed FWD in string form.
 *
 * # Errors
 * A PATH-decode error.
 */
pub fn fwd_src_path(fwd: &ParsedFwd) -> Result<String, BuildError> {
    crate::path::tlv_to_path(&fwd.src)
}

/* -------------------------------------------------------------- reply reads --- */

/**
 * @brief The reply token that ends @p path, or `None` (RFC-0030 §9.1, §9.2 condition 1).
 *
 * The path's last record, when it is a literal segment that begins `~o`; PAIR records before
 * it are stepped over, and nothing earlier is searched. A requester reads it off a reply
 * write's `dst` (`reply_token(&parsed.dst)`) and correlates the reply by this token alone,
 * never by the rest of the route: it names at most one pending request. A producer reads it
 * off a subscribe's `src` to drop it from the composed target (RFC-0021 Amendment 4).
 * Matching is the requester's (the token, the egress the reply arrived through, the payload's
 * shape, an empty `src`); this codec only reads the bytes. Vector-pinned: `fwd-reply-result`,
 * `reply-0x15-forward-chain`, `subscriber/append-composed-target-drops-token`.
 */
pub fn reply_token(path: &Tlv) -> Option<&str> {
    let body = &path.payload;
    let (mut at, mut last) = (0usize, None);
    while at < body.len() {
        // A literal record is `len, bytes`; an escape is `00, kind, len, bytes` (RFC-0018 §8).
        let (start, len) = match body[at] {
            0 => (at + 3, *body.get(at + 2)? as usize),
            n => (at + 1, n as usize),
        };
        last = (body[at] != 0).then_some(start..start + len);
        at = start + len;
    }
    let token = core::str::from_utf8(body.get(last?)?).ok()?;
    (token.as_bytes().starts_with(REPLY_TOKEN_PREFIX) && segment_spelling(token).is_ok())
        .then_some(token)
}

/**
 * @brief The ERROR a reply write carries as its top-level payload, or `None` (RFC-0030 §8.6).
 *
 * Only a top-level `ERROR` is an error. A `STATUS{ ERROR }`, the pre-RFC-0030 spelling, is not:
 * to a recorded `WRITE` it is no well-formed result, and to a recorded `READ` it is the value
 * read (vector `fwd/reply-error-wrapped-not-an-error`).
 */
fn reply_error_tlv(reply: &ParsedFwd) -> Option<&Tlv> {
    reply
        .payload
        .as_ref()
        .filter(|p| p.type_code == type_code::ERROR)
}

/**
 * @brief The registered wire ERROR code of a reply write's top-level `ERROR{ VALUE u16 }`
 * payload (RFC-0002), or 0 when the payload is no ERROR or carries the string-form identity
 * (see [`reply_error_path`]).
 *
 * The identity is the ERROR's first child (RFC-0002 §C); detail after it, such as a
 * `DESCRIPTION`, changes nothing (vector `fwd/fwd-reply-error-with-description`).
 */
pub fn reply_error_code(reply: &ParsedFwd) -> u16 {
    if let Some(err) = reply_error_tlv(reply) {
        if let Some(id) = err.children.first() {
            if id.type_code == type_code::VALUE && id.payload.len() >= 2 {
                return id.payload[0] as u16 | ((id.payload[1] as u16) << 8);
            }
        }
    }
    0
}

/**
 * @brief The string-form `tr::…` identity of a reply write's top-level `ERROR{ NAME }`
 * payload (RFC-0002), or `None` when the payload is no ERROR or carries a registered-code
 * identity (see [`reply_error_code`]).
 *
 * # Errors
 * [`BuildError::InvalidUtf8`] if the NAME identity is not valid UTF-8.
 */
pub fn reply_error_path(reply: &ParsedFwd) -> Result<Option<String>, BuildError> {
    if let Some(err) = reply_error_tlv(reply) {
        if let Some(id) = err.children.first() {
            if id.type_code == type_code::NAME {
                return Ok(Some(id.payload_str()?.into()));
            }
        }
    }
    Ok(None)
}

/**
 * @brief Convenience: build a `dst`/`src` PATH from a rooted string (for callers that
 * have string paths rather than segment slices).
 *
 * # Errors
 * A path validation error.
 */
pub fn path_tlv_from_str(text: &str) -> Result<Tlv, BuildError> {
    path_to_tlv(text)
}
