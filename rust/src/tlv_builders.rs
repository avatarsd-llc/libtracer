// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/*!
 * @brief Typed TLV builders and child-lookup accessors (Unit 1).
 *
 * This is the base of the typed protocol tier that sits on top of the raw wire
 * codec in [`crate`]. It produces the EXACT wire bytes the shared conformance
 * vectors pin (`conformance/vectors/v1/`) — nothing here invents wire
 * structure; every builder returns a [`Tlv`] node that [`crate::encode`] renders
 * to bytes byte-for-byte with the C++ core (`cpp/core/`) and the TypeScript client
 * (`typescript`). See `docs/reference/05-protocol-tlvs.md`.
 */

use alloc::vec::Vec;

use crate::{type_code, Opt, Timestamp, Tlv, Trailer};

/**
 * @brief Maximum bytes in a single path/name segment (reference/03 §path syntax,
 * `core` `kMaxSegmentBytes`).
 */
pub const MAX_SEGMENT_BYTES: usize = 64;
/**
 * @brief Maximum number of segments in a path (`core` `kMaxSegments`).
 *
 * Repriced 32 → 255 by RFC-0023: chosen so every per-segment quantity stays `u8`-representable,
 * not inherited from a parser guard. Under the current NAME-TLV body encoding each segment costs
 * Under RFC-0018's packed body a segment costs `1 + len`, so a one-byte segment is 2 bytes and
 * [`MAX_PATH_BYTES`] admits 512 records — this COUNT is what binds now. (Before the packing a
 * segment cost `4 + len`, so 204 segments filled the byte cap and the count clause could never
 * fire.) The `path/path-deep-255-packed` conformance vector pins the crossover.
 */
pub const MAX_SEGMENTS: usize = 255;
/**
 * @brief Maximum total encoded NAME-child bytes in a PATH payload (`core`
 * `kMaxPathBytes`). Mirrors `cpp/core/src/path.cpp`, which caps the accumulated
 * NAME-TLV payload (4 bytes overhead + segment bytes each).
 */
pub const MAX_PATH_BYTES: usize = 1024;

/**
 * @brief A typed-tier build/parse failure. Kept SEPARATE from the codec-fault
 * [`crate::Error`]: these are semantic (path/schema) rejections, not wire
 * framing faults. Each maps to a registered protocol error concept (see
 * `crate::error_registry`).
 */
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum BuildError {
    /** @brief A segment was empty or exceeded [`MAX_SEGMENT_BYTES`] (`tr::path::invalid`). */
    SegmentLength,
    /** @brief A segment held a reserved character `/ : . [ ] * ?` (`tr::path::invalid`). */
    ReservedChar,
    /**
     * @brief The reply-token prefix `~o` was misplaced (`tr::path::invalid`): a name to be minted
     * begins with it, which reference/03 §Reserved segment prefix refuses, or a reply token does
     * not (RFC-0030 §9.1).
     */
    ReplyToken,
    /** @brief A path had zero segments where at least one is required (`tr::path::invalid`). */
    EmptyPath,
    /** @brief A path exceeded [`MAX_SEGMENTS`] segments (`tr::path::invalid`). */
    TooManySegments,
    /** @brief A path's encoded NAME payload exceeded [`MAX_PATH_BYTES`] (`tr::path::invalid`). */
    PathTooLong,
    /** @brief A path string was not rooted at `/` (`tr::path::invalid`). */
    NotRooted,
    /** @brief A `:field` selector was empty or malformed (`tr::path::invalid`). */
    InvalidField,
    /**
     * @brief A `:field` index names no entry: it is above 65535, the largest slot a `FIELD`
     * index addresses, or wider than its `u32` (`tr::path::not_found`, RFC-0030 §9.7).
     */
    NoEntry,
    /**
     * @brief A structured TLV did not match its expected shape / a child had the wrong
     * type code (`tr::schema::type_mismatch`).
     */
    TypeMismatch,
    /**
     * @brief Bytes that should be UTF-8 (a NAME/DESCRIPTION payload) were not
     * (`tr::path::invalid`).
     */
    InvalidUtf8,
    /**
     * @brief A tree carried an ill-formed `PATH_REF`, so [`crate::encode`] refused it
     * (`tr::frame::invalid`).
     *
     * The one shape-rather-than-semantics member of this enum, and the one that is a CODEC
     * fault surfaced through this channel rather than a path/schema rejection: a builder that
     * returns bytes has to say something when the codec emits none, and returning `Ok` over an
     * empty `Vec` would hand a caller a frame that is silently nothing. See
     * [`crate::encode`]'s postcondition for what makes a `PATH_REF` ill-formed.
     */
    InvalidPathRef,
}

const RESERVED_CHARS: &[u8] = b"/:.[]*?";

/**
 * @brief The reserved reply-token prefix `~o` (`7E 6F`): a segment that begins with it is a
 * requester's reply token, never a name (RFC-0030 §9.1, reference/03 §Reserved segment prefix).
 */
pub const REPLY_TOKEN_PREFIX: &[u8] = b"~o";

/**
 * @brief The spelling rules a segment record obeys on the wire: 1..64 UTF-8 bytes, no reserved
 * character. A reply token obeys them too, so a reply path renders ([`crate::path::tlv_to_path`]).
 */
pub(crate) fn segment_spelling(segment: &str) -> Result<(), BuildError> {
    let bytes = segment.as_bytes();
    if bytes.is_empty() || bytes.len() > MAX_SEGMENT_BYTES {
        return Err(BuildError::SegmentLength);
    }
    if bytes.iter().any(|b| RESERVED_CHARS.contains(b)) {
        return Err(BuildError::ReservedChar);
    }
    Ok(())
}

/**
 * @brief Validate a single path/name segment against the addressing rules: 1..64 UTF-8
 * bytes, no reserved character `/ : . [ ] * ?`, and no leading reply-token prefix `~o`
 * (reference/03 §Reserved segment prefix). `~` alone, or `~o` after the first byte, is an
 * ordinary name. Vector-pinned: `path/segment-reserved-reply-token`.
 *
 * # Errors
 * [`BuildError::SegmentLength`], [`BuildError::ReservedChar`] or [`BuildError::ReplyToken`]
 * on violation.
 */
pub fn validate_segment(segment: &str) -> Result<(), BuildError> {
    segment_spelling(segment)?;
    if segment.as_bytes().starts_with(REPLY_TOKEN_PREFIX) {
        return Err(BuildError::ReplyToken);
    }
    Ok(())
}

/**
 * @brief Validate a reply token: one segment that begins with [`REPLY_TOKEN_PREFIX`] and
 * otherwise obeys the segment spelling rules (RFC-0030 §9.1). Its bytes after the prefix are
 * the requester's own; nothing else reads them.
 *
 * # Errors
 * [`BuildError::SegmentLength`], [`BuildError::ReservedChar`], or [`BuildError::ReplyToken`]
 * when the prefix is missing.
 */
pub fn validate_reply_token(token: &str) -> Result<(), BuildError> {
    segment_spelling(token)?;
    if !token.as_bytes().starts_with(REPLY_TOKEN_PREFIX) {
        return Err(BuildError::ReplyToken);
    }
    Ok(())
}

/* --------------------------------------------------------------- opt help --- */

impl Opt {
    /**
     * @brief A structured option byte: only `PL=1` (bit 6) set, all else clear — the
     * `0x40` opt every structured container (PATH, SUBSCRIBER, FIELD, FWD, …)
     * carries at rest.
     */
    pub const fn structured() -> Opt {
        Opt {
            pl: true,
            ts: false,
            cr: false,
            ll: false,
            cw: false,
            tf: false,
        }
    }
}

/**
 * @brief Build an [`Opt`] from explicit flags, mirroring the TypeScript `opt()` helper.
 * A convenience over the struct literal for the typed builders.
 *
 * Bits, MSB→LSB in the wire byte: `PL | TS | CR | LL | CW | TF`.
 */
pub const fn opt(pl: bool, ts: bool, cr: bool, ll: bool, cw: bool, tf: bool) -> Opt {
    Opt {
        pl,
        ts,
        cr,
        ll,
        cw,
        tf,
    }
}

/* ------------------------------------------------------------- value nodes --- */

/**
 * @brief Option selectors for [`value_opts`]. Mirror the wire opt/trailer fields the
 * codec pins (vectors `value-ll-u32`, `value-crc32c`, `value-crc16`,
 * `value-ts-abs`).
 */
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub struct ValueOptions {
    /** @brief Use the 32-bit length field (`opt.LL=1`, 6-byte header). Default: 16-bit. */
    pub long_length: bool,
    /** @brief Emit a CRC trailer over the payload (+ timestamp bytes). Default: none. */
    pub crc: bool,
    /** @brief With [`ValueOptions::crc`], use CRC-16-CCITT (`opt.CW=1`) instead of CRC-32C. */
    pub crc16: bool,
    /** @brief Absolute u64 wire timestamp (ns since epoch) → `opt.TS=1, TF=0`. */
    pub timestamp_ns: Option<u64>,
    /**
     * @brief Relative i32 wire timestamp (ns) → `opt.TS=1, TF=1`. Ignored if
     * [`ValueOptions::timestamp_ns`] is set.
     */
    pub timestamp_rel_ns: Option<i32>,
}

/**
 * @brief Build a plain opaque VALUE TLV (`type=0x01`, no trailer). Vector-pinned:
 * `value-bool-true`.
 */
pub fn value(payload: &[u8]) -> Tlv {
    value_opts(payload, &ValueOptions::default())
}

/**
 * @brief Build a VALUE TLV (`type=0x01`) with length-width / CRC / wire-timestamp
 * selectors. Vector-pinned: `value-ll-u32`, `value-crc32c`, `value-crc16`,
 * `value-ts-abs`.
 */
pub fn value_opts(payload: &[u8], opts: &ValueOptions) -> Tlv {
    let has_abs = opts.timestamp_ns.is_some();
    let has_rel = !has_abs && opts.timestamp_rel_ns.is_some();
    let has_ts = has_abs || has_rel;

    let trailer = if has_ts {
        let ts = if has_abs {
            Timestamp {
                relative: false,
                value: opts.timestamp_ns.unwrap() as i64,
            }
        } else {
            Timestamp {
                relative: true,
                value: opts.timestamp_rel_ns.unwrap() as i64,
            }
        };
        Some(Trailer {
            ts: Some(ts),
            crc: None,
        })
    } else {
        None
    };

    Tlv {
        type_code: type_code::VALUE,
        opt: opt(
            false,
            has_ts,
            opts.crc,
            opts.long_length,
            opts.crc16,
            has_rel,
        ),
        payload: payload.to_vec(),
        children: Vec::new(),
        trailer,
    }
}

/** @brief A 1-byte VALUE TLV node (e.g. the FWD `op` discriminant, an ACE flag). */
pub fn value_u8(v: u8) -> Tlv {
    value(&[v])
}

/** @brief A little-endian u16 VALUE TLV node (e.g. an ERROR code, a delivery-policy word). */
pub fn value_u16(v: u16) -> Tlv {
    value(&v.to_le_bytes())
}

/** @brief A little-endian u32 VALUE TLV node (e.g. a FIELD `[N]` index, an ACE `access_mask`). */
pub fn value_u32(v: u32) -> Tlv {
    value(&v.to_le_bytes())
}

/** @brief A little-endian u64 VALUE TLV node (e.g. an ACE `expires_ns`). */
pub fn value_u64(v: u64) -> Tlv {
    value(&v.to_le_bytes())
}

/* -------------------------------------------------------------- name/path --- */

/**
 * @brief Build a NAME TLV (`type=0x02`) for one path segment after validating it
 * (1..64 UTF-8 bytes, no reserved characters, no leading `~o`).
 *
 * # Errors
 * [`BuildError::SegmentLength`] / [`BuildError::ReservedChar`] /
 * [`BuildError::ReplyToken`] on an invalid segment.
 */
pub fn name(segment: &str) -> Result<Tlv, BuildError> {
    validate_segment(segment)?;
    Ok(raw_name(segment.as_bytes()))
}

/**
 * @brief Build a NAME TLV (`type=0x02`) carrying arbitrary text — the KEY of a
 * structured record's field, or a string field VALUE that is not an address segment.
 * Bounded by the 64-byte NAME budget, but NOT by the reserved-character predicate.
 *
 * `NAME` is the wire's only string node, so it spells two different things. As an
 * *address* segment it must satisfy the addressing grammar, and [`name`] enforces
 * that. As a *string value* inside SETTINGS or SPEC it is just text, and it routinely
 * contains characters an address may not — most obviously an `addr` dotted quad
 * (`"127.0.0.1"`), whose `.` [`name`] rejects outright. The reference C++ emitter
 * draws the same line: `emit_name` writes the bytes and validates nothing.
 *
 * # Errors
 * [`BuildError::SegmentLength`] if the text is empty or over
 * [`MAX_SEGMENT_BYTES`] UTF-8 bytes.
 */
pub fn text_name(text: &str) -> Result<Tlv, BuildError> {
    let bytes = text.as_bytes();
    if bytes.is_empty() || bytes.len() > MAX_SEGMENT_BYTES {
        return Err(BuildError::SegmentLength);
    }
    Ok(raw_name(bytes))
}

/** @brief The NAME node itself, over already-checked bytes. */
fn raw_name(payload: &[u8]) -> Tlv {
    Tlv {
        type_code: type_code::NAME,
        opt: Opt::default(),
        payload: payload.to_vec(),
        children: Vec::new(),
        trailer: None,
    }
}

/**
 * @brief Build a PATH TLV (`type=0x06`, `PL=1`) from segments — one validated NAME
 * child per segment. Vector-pinned: `path-sensor-temp`; normative byte layout
 * reference/05 §0x06.
 *
 * # Errors
 * [`BuildError::EmptyPath`], [`BuildError::TooManySegments`],
 * [`BuildError::PathTooLong`], or a per-segment error from [`validate_segment`] (including
 * [`BuildError::ReplyToken`]: a reply path is built with [`reply_path`]).
 */
pub fn path(segments: &[&str]) -> Result<Tlv, BuildError> {
    if segments.is_empty() {
        return Err(BuildError::EmptyPath);
    }
    if segments.len() > MAX_SEGMENTS {
        return Err(BuildError::TooManySegments);
    }
    let mut payload = Vec::new();
    for seg in segments {
        validate_segment(seg)?;
        // RFC-0018: one packed record per segment — `[u8 len][utf8]`, no per-segment TLV
        // header and therefore no per-segment option byte, which is what gives an address
        // exactly one spelling. `validate_segment` already bounded the segment at
        // MAX_SEGMENT_BYTES (64), well inside the record's `u8` length field.
        payload.push(seg.len() as u8);
        payload.extend_from_slice(seg.as_bytes());
        if payload.len() > MAX_PATH_BYTES {
            return Err(BuildError::PathTooLong);
        }
    }
    Ok(Tlv {
        type_code: type_code::PATH,
        // `opt.PL = 0`: a packed body is NOT a child run, and a set PL would make a generic
        // walker read the first body bytes as a TLV header (RFC-0018 §5).
        opt: Opt::default(),
        payload,
        children: Vec::new(),
        trailer: None,
    })
}

/**
 * @brief The empty PATH (`06 00 00 00`): the `src` of a request that wants no reply and of
 * every reply write (RFC-0030 §8.3, §8.5). A hop never grows it.
 */
pub fn empty_path() -> Tlv {
    Tlv {
        type_code: type_code::PATH,
        opt: Opt::default(),
        payload: Vec::new(),
        children: Vec::new(),
        trailer: None,
    }
}

/**
 * @brief Build a reply path: the reply endpoint's @p route followed by one reply @p token
 * (RFC-0030 §8.2). It is the `src` a request seeds when it wants a reply; @p route may be
 * empty, and the token alone is then the reply path. The requester mints the token and
 * matches a reply by it ([`crate::fwd::reply_token`]).
 *
 * # Errors
 * Any error from [`path`] over @p route, from [`validate_reply_token`], or
 * [`BuildError::TooManySegments`] / [`BuildError::PathTooLong`] once the token is added.
 */
pub fn reply_path(route: &[&str], token: &str) -> Result<Tlv, BuildError> {
    validate_reply_token(token)?;
    if route.len() >= MAX_SEGMENTS {
        return Err(BuildError::TooManySegments);
    }
    let mut out = if route.is_empty() {
        empty_path()
    } else {
        path(route)?
    };
    out.payload.push(token.len() as u8);
    out.payload.extend_from_slice(token.as_bytes());
    if out.payload.len() > MAX_PATH_BYTES {
        return Err(BuildError::PathTooLong);
    }
    Ok(out)
}

/**
 * @brief The `len == 0` ESCAPE record's length byte — RFC-0018 §8 / §5.4 Amendment 1.
 *
 * An escape is `00 <u8 kind> <u8 len> <len bytes>`, total `3 + len`. It is **admissible in a
 * frame path** — a forwarder steps over one whose `kind` it does not implement rather than
 * dropping a frame it is only relaying — and **rejected in canonical / key context**, because
 * an escape is not canonical bytes. This binding never mints one; `kind = 0x16` is the
 * RFC-0029 PAIR element.
 */
pub const PACKED_ESCAPE_LEN: u8 = 0;

/** @brief Bytes of an escape record beyond its declared payload: `00`, kind, len. */
pub const PACKED_ESCAPE_OVERHEAD: usize = 3;

/**
 * @brief Walk @p body as packed segment records in **canonical / key** context.
 *
 * Yields each literal segment's bytes in order. The escape is REFUSED here rather than
 * skipped: this is the context a vertex-map key is built in, and a key that carried a label
 * would break the byte-prefix-implies-ancestor invariant the whole addressing model rests on
 * (RFC-0018 §5.1 / §5.4).
 *
 * # Errors
 * [`BuildError::SegmentLength`] when the records do not tile @p body exactly, or when one is
 * the `len == 0` escape.
 */
pub fn packed_segments(body: &[u8]) -> Result<Vec<&[u8]>, BuildError> {
    let mut out = Vec::new();
    let mut at = 0usize;
    while at < body.len() {
        let len = body[at] as usize;
        if len == PACKED_ESCAPE_LEN as usize || at + 1 + len > body.len() {
            return Err(BuildError::SegmentLength);
        }
        out.push(&body[at + 1..at + 1 + len]);
        at += 1 + len;
    }
    Ok(out)
}

/**
 * @brief One bound-path element: a node-scoped reference to one host's own vertex
 * (RFC-0024 §4.4).
 *
 * Element 0 is the origin's reference to its first-hop connection vertex; the last element
 * is the terminus host's reference to the target vertex itself. Nothing in an element means
 * anything anywhere but on the host that minted it, so no codec can validate one — it is an
 * address, never a capability.
 */
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub struct PathRefElement {
    /** @brief The minting host's vertex-map index (u32 LE). */
    pub index: u32,
    /** @brief That vertex's retirement generation at mint time (u32 LE; saturates, never wraps). */
    pub generation: u32,
}

/**
 * @brief Read element @p `i` out of a decoded PATH_REF's payload (little-endian, both fields).
 *
 * Returns `None` when the payload is too short to hold element `i` — i.e. `i` is at or past
 * `payload.len() / 8`.
 */
pub fn path_ref_element(payload: &[u8], i: usize) -> Option<PathRefElement> {
    let start = i.checked_mul(crate::PATH_REF_ELEMENT_BYTES)?;
    let e = payload.get(start..start + crate::PATH_REF_ELEMENT_BYTES)?;
    Some(PathRefElement {
        index: u32::from_le_bytes([e[0], e[1], e[2], e[3]]),
        generation: u32::from_le_bytes([e[4], e[5], e[6], e[7]]),
    })
}

/**
 * @brief Build a SUBSCRIBER TLV (`type=0x04`, `PL=1`) wrapping a target PATH — the
 * payload of a subscribe-write (reference/05 §0x04). Vector-pinned:
 * `subscriber-path` = `SUBSCRIBER{ PATH{ NAME "sensor", NAME "temp" } }`.
 *
 * The target is a place on the producer, resolved from the producer's own root whoever
 * writes the record (RFC-0021 Amendment 2, rule 1). A consumer that subscribes for itself
 * names no target: [`crate::structured::subscriber_to_writer`].
 *
 * # Errors
 * Any error from building the target [`path`].
 */
pub fn subscriber(target_path: &[&str]) -> Result<Tlv, BuildError> {
    Ok(Tlv {
        type_code: type_code::SUBSCRIBER,
        opt: Opt::structured(),
        payload: Vec::new(),
        children: alloc::vec![path(target_path)?],
        trailer: None,
    })
}

/* --------------------------------------------------------------- accessors --- */

impl Tlv {
    /** @brief The first child with the given `type_code`, or `None`. */
    pub fn first_child(&self, type_code: u8) -> Option<&Tlv> {
        self.children.iter().find(|c| c.type_code == type_code)
    }

    /** @brief The child at `index`, or `None` if out of range. */
    pub fn child_at(&self, index: usize) -> Option<&Tlv> {
        self.children.get(index)
    }

    /** @brief Iterate the children with the given `type_code`. */
    pub fn children_of_type(&self, type_code: u8) -> impl Iterator<Item = &Tlv> {
        self.children
            .iter()
            .filter(move |c| c.type_code == type_code)
    }

    /**
     * @brief The opaque payload interpreted as UTF-8 (for NAME / DESCRIPTION).
     *
     * # Errors
     * [`BuildError::InvalidUtf8`] if the payload is not valid UTF-8.
     */
    pub fn payload_str(&self) -> Result<&str, BuildError> {
        core::str::from_utf8(&self.payload).map_err(|_| BuildError::InvalidUtf8)
    }

    /**
     * @brief The opaque payload interpreted as a little-endian unsigned integer (up to
     * 8 bytes; extra leading zero-extension). Returns 0 for an empty payload.
     */
    pub fn payload_uint(&self) -> u64 {
        let mut v = 0u64;
        for (i, &b) in self.payload.iter().take(8).enumerate() {
            v |= (b as u64) << (8 * i);
        }
        v
    }
}
