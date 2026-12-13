// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/*!
 * @brief `:field` selector — FIELD TLV (`0x10`) build/parse (Unit 5).
 *
 * The control-plane `:field` selector (RFC-0004 §C, ADR-0035): a structured TLV
 * whose children are per-level `NAME [+ VALUE index [+ VALUE generation]] [+ VALUE index_mode]`
 * runs. Mirrors `bindings/typescript/packages/client/src/fwd.ts` `fieldTlv` /
 * `decodeField` and the C++ `selector_to_field` (`core/src/op_resolve_walk.hpp`).
 * Vector-pinned: `field-append`, `field-indexed`, `field-nested`, `element-generation`.
 *
 * A `:subscribers` entry's identity, [`SubscriberEntry`], is what an append or a replace
 * answers (RFC-0030 §9.7) and what a level's generation names.
 */

use alloc::string::{String, ToString};
use alloc::vec::Vec;

use crate::tlv_builders::{name, value, value_u32, value_u8, BuildError, MAX_SEGMENT_BYTES};
use crate::{type_code, Opt, Tlv};

/** @brief Max levels in a `:field` selector (`core` `kMaxFieldDepth`). */
pub const MAX_FIELD_DEPTH: usize = 8;

/**
 * @brief The index mode of one `:field` level, matching the FIELD wire `index_mode`
 * VALUE (RFC-0004 §C).
 */
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum FieldMode {
    /** @brief No brackets — a plain scalar field (`index_mode` absent / 0). */
    Scalar,
    /**
     * @brief `[N]` element or `[]` append (`index_mode=1`); the index is carried
     * separately when present.
     */
    Element,
    /** @brief `[*]` wildcard (`index_mode=2`) — subscriber-path targets only. */
    Wildcard,
}

/** @brief The largest slot a `FIELD` index addresses (RFC-0030 §9.7). */
pub const MAX_FIELD_INDEX: u32 = 0xFFFF;

/**
 * @brief One `:subscribers` entry's identity: its slot and the generation it was minted
 * (RFC-0030 §9.7).
 *
 * An append or a replace that installs an edge answers it, as one 8-byte `VALUE`
 * ([`subscriber_entry`]), and an `[N]` level that carries the generation names that one entry
 * ([`FieldLevel::entry`]).
 */
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct SubscriberEntry {
    /** @brief The slot index, the `N` of `:subscribers[N]`. */
    pub slot: u32,
    /** @brief The generation the entry was minted; never 0 for an entry the wire installed. */
    pub generation: u32,
}

/**
 * @brief Read an append's or a replace's result payload: one `VALUE` of exactly 8 bytes, the
 * `u32` slot then the `u32` generation, little-endian. Vector-pinned:
 * `subscriber/append-returns-identity`.
 *
 * # Errors
 * [`BuildError::TypeMismatch`] when the payload is not a `VALUE` of 8 bytes.
 */
pub fn subscriber_entry(tlv: &Tlv) -> Result<SubscriberEntry, BuildError> {
    if tlv.type_code != type_code::VALUE || tlv.payload.len() != 8 {
        return Err(BuildError::TypeMismatch);
    }
    let word = |at: usize| u32::from_le_bytes(tlv.payload[at..at + 4].try_into().unwrap());
    Ok(SubscriberEntry {
        slot: word(0),
        generation: word(4),
    })
}

/** @brief The 8-byte `VALUE` an append or a replace answers for @p entry. */
pub fn subscriber_entry_value(entry: SubscriberEntry) -> Tlv {
    let mut raw = [0u8; 8];
    raw[..4].copy_from_slice(&entry.slot.to_le_bytes());
    raw[4..].copy_from_slice(&entry.generation.to_le_bytes());
    value(&raw)
}

/** @brief One level of a `:field` selector chain. */
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct FieldLevel {
    /** @brief The level's field name (e.g. `"subscribers"`, `"settings"`). */
    pub name: String,
    /**
     * @brief The `[N]` index of an element selector; `None` for `[]` append or wildcard. A
     * scalar level has none from [`parse_field`], but one decoded off the wire may carry one,
     * and [`field_tlv`] encodes it back.
     */
    pub index: Option<u32>,
    /**
     * @brief The generation an `[N]` level names (RFC-0030 §9.7): the level then reaches the
     * entry in slot `N` only while it holds this generation. `None` names whatever is there.
     */
    pub generation: Option<u32>,
    /** @brief The level's mode. */
    pub mode: FieldMode,
}

impl FieldLevel {
    /** @brief A scalar level (`name`, no brackets). */
    pub fn scalar(name: &str) -> FieldLevel {
        FieldLevel {
            name: name.to_string(),
            index: None,
            generation: None,
            mode: FieldMode::Scalar,
        }
    }

    /** @brief An indexed element level (`name[index]`). */
    pub fn indexed(name: &str, index: u32) -> FieldLevel {
        FieldLevel {
            name: name.to_string(),
            index: Some(index),
            generation: None,
            mode: FieldMode::Element,
        }
    }

    /** @brief The level naming one entry by its identity (`name[slot]`, carrying its generation). */
    pub fn entry(name: &str, entry: SubscriberEntry) -> FieldLevel {
        FieldLevel {
            name: name.to_string(),
            index: Some(entry.slot),
            generation: Some(entry.generation),
            mode: FieldMode::Element,
        }
    }

    /** @brief An append element level (`name[]`). */
    pub fn append(name: &str) -> FieldLevel {
        FieldLevel {
            name: name.to_string(),
            index: None,
            generation: None,
            mode: FieldMode::Element,
        }
    }

    /** @brief A wildcard level (`name[*]`). */
    pub fn wildcard(name: &str) -> FieldLevel {
        FieldLevel {
            name: name.to_string(),
            index: None,
            generation: None,
            mode: FieldMode::Wildcard,
        }
    }
}

/**
 * @brief Parse a `:field` selector string into its levels. Accepts an optional leading
 * `:`; levels split on `.`; each level may carry a trailing `[N]`, `[]`
 * (append), or `[*]` (wildcard).
 *
 * `":subscribers[]"` → one append level; `":subscribers[3]"` → one indexed
 * level; `":settings.app"` → two scalar levels.
 *
 * # Errors
 * [`BuildError::InvalidField`] on an empty selector or a malformed level,
 * [`BuildError::TooManySegments`] beyond [`MAX_FIELD_DEPTH`], or a per-name
 * segment error.
 */
pub fn parse_field(field: &str) -> Result<Vec<FieldLevel>, BuildError> {
    let body = field.strip_prefix(':').unwrap_or(field);
    if body.is_empty() {
        return Err(BuildError::InvalidField);
    }
    let mut levels = Vec::new();
    for part in body.split('.') {
        levels.push(parse_level(part)?);
        if levels.len() > MAX_FIELD_DEPTH {
            return Err(BuildError::TooManySegments);
        }
    }
    Ok(levels)
}

fn parse_level(part: &str) -> Result<FieldLevel, BuildError> {
    match part.find('[') {
        None => {
            if part.is_empty() {
                return Err(BuildError::InvalidField);
            }
            Ok(FieldLevel::scalar(part))
        }
        Some(br) => {
            if !part.ends_with(']') {
                return Err(BuildError::InvalidField);
            }
            let name = &part[..br];
            if name.is_empty() {
                return Err(BuildError::InvalidField);
            }
            let inner = &part[br + 1..part.len() - 1];
            if inner == "*" {
                Ok(FieldLevel::wildcard(name))
            } else if inner.is_empty() {
                Ok(FieldLevel::append(name))
            } else {
                let index: u32 = inner.parse().map_err(|_| BuildError::InvalidField)?;
                Ok(FieldLevel::indexed(name, index))
            }
        }
    }
}

/**
 * @brief Build a FIELD TLV node (`type=0x10`, `PL=1`) from its levels. Each level emits
 * a `NAME`, then its u32 index VALUE when it has one, the u32 generation VALUE when it
 * carries one, and the `index_mode` VALUE (`Element`=1, `Wildcard`=2, `Scalar`=0). A scalar
 * level with no index emits neither VALUE.
 *
 * # Errors
 * [`BuildError::InvalidField`] on zero levels or a generation anywhere but an `Element` level
 * with an index, [`BuildError::TooManySegments`]
 * beyond [`MAX_FIELD_DEPTH`], or a per-name segment error.
 */
pub fn field_tlv(levels: &[FieldLevel]) -> Result<Tlv, BuildError> {
    if levels.is_empty() {
        return Err(BuildError::InvalidField);
    }
    if levels.len() > MAX_FIELD_DEPTH {
        return Err(BuildError::TooManySegments);
    }
    let mut children = Vec::new();
    for level in levels {
        if level.generation.is_some() && (level.mode != FieldMode::Element || level.index.is_none())
        {
            return Err(BuildError::InvalidField);
        }
        children.push(name(&level.name)?);
        match level.mode {
            FieldMode::Wildcard => children.push(value_u8(2)),
            FieldMode::Element => {
                if let Some(index) = level.index {
                    children.push(value_u32(index));
                }
                if let Some(generation) = level.generation {
                    children.push(value_u32(generation));
                }
                children.push(value_u8(1));
            }
            FieldMode::Scalar => {
                if let Some(index) = level.index {
                    children.push(value_u32(index));
                    children.push(value_u8(0));
                }
            }
        }
    }
    Ok(Tlv {
        type_code: type_code::FIELD,
        opt: Opt::structured(),
        payload: Vec::new(),
        children,
        trailer: None,
    })
}

/**
 * @brief Build a FIELD TLV from a `:field` selector string. Vector-pinned:
 * `field-append`, `field-indexed`, `field-nested`.
 *
 * # Errors
 * Any error from [`parse_field`] or [`field_tlv`].
 */
pub fn encode_field(field: &str) -> Result<Tlv, BuildError> {
    field_tlv(&parse_field(field)?)
}

/**
 * @brief Parse a FIELD TLV back into its levels (the inverse of [`field_tlv`]), as the C++
 * `selector_to_field` reads them.
 *
 * Each level is a `NAME` and then up to three `VALUE`s, read by position: none is a scalar;
 * one is the `index_mode`; two are the index and the mode; three are the index, the generation
 * and the mode. A generation is legal only between an index and an `Element` mode, is exactly
 * 4 bytes, and appears at most once in a selector (RFC-0030 §9.7).
 *
 * # Errors
 * - [`BuildError::TypeMismatch`] if the TLV is not a FIELD, or [`BuildError::InvalidUtf8`] on
 *   a non-UTF-8 name.
 * - [`BuildError::InvalidField`], as the C++ reference answers `tr::path::invalid`: a level
 *   that does not start with a `NAME` (a fourth `VALUE` included), a name over
 *   [`MAX_SEGMENT_BYTES`], more than [`MAX_FIELD_DEPTH`] levels, an `index_mode` outside
 *   `0..=2`, a generation on a level that is not `Element`, a generation that is not 4 bytes,
 *   or a second generation. Where a `Wildcard` is served is the resolver's rule, not this
 *   codec's.
 * - [`BuildError::NoEntry`] on an index above [`MAX_FIELD_INDEX`] or wider than 4 bytes,
 *   reported only when the selector is otherwise well formed.
 */
pub fn parse_field_tlv(tlv: &Tlv) -> Result<Vec<FieldLevel>, BuildError> {
    if tlv.type_code != type_code::FIELD {
        return Err(BuildError::TypeMismatch);
    }
    let mut levels = Vec::new();
    let mut generations = 0;
    let mut no_entry = false;
    let mut ch = tlv.children.iter().peekable();
    while let Some(head) = ch.next() {
        if head.type_code != type_code::NAME
            || head.payload.len() > MAX_SEGMENT_BYTES
            || levels.len() == MAX_FIELD_DEPTH
        {
            return Err(BuildError::InvalidField);
        }
        let name = head.payload_str()?.to_string();
        let mut vals: Vec<&Tlv> = Vec::new();
        while vals.len() < 3 {
            match ch.next_if(|t| t.type_code == type_code::VALUE) {
                Some(v) => vals.push(v),
                None => break,
            }
        }
        let mode = match vals.last().map_or(0, |m| m.payload_uint() as u8) {
            0 => FieldMode::Scalar,
            1 => FieldMode::Element,
            2 => FieldMode::Wildcard,
            _ => return Err(BuildError::InvalidField),
        };
        let index = (vals.len() >= 2).then(|| vals[0]);
        let generation = (vals.len() == 3).then(|| vals[1]);
        if let Some(g) = generation {
            if mode != FieldMode::Element || g.payload.len() != 4 {
                return Err(BuildError::InvalidField);
            }
            generations += 1;
        }
        if let Some(i) = index {
            no_entry |= i.payload.len() > 4 || i.payload_uint() > u64::from(MAX_FIELD_INDEX);
        }
        levels.push(FieldLevel {
            name,
            index: index.map(|i| i.payload_uint() as u32),
            generation: generation.map(|g| g.payload_uint() as u32),
            mode,
        });
    }
    if generations > 1 {
        return Err(BuildError::InvalidField);
    }
    if no_entry {
        return Err(BuildError::NoEntry);
    }
    Ok(levels)
}
