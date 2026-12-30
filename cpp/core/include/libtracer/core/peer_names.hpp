/**
 * @file
 * @brief The lasting names of one listener's sessions (RFC-0031 Amendment 1, #3513).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <span>
#include <string_view>
#include <type_traits>

#include "libtracer/core/config.hpp"
#include "libtracer/core/function_ref.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/pair.hpp"
#include "libtracer/core/path.hpp"
#include "libtracer/core/sync.hpp"

namespace tr::net {

/** @brief The most characters a lasting name has: the 32 a node must accept (RFC-0031
 *         Amendment 1 rule 4). */
inline constexpr std::size_t kLastingNameChars = 32;
static_assert(kLastingNameChars <= kPeerNameChars, "a peer-name scratch holds a lasting name");

/** @brief True iff @p name may be a lasting name: one legal segment, with no `~`, that fits. */
[[nodiscard]] inline bool valid_lasting_name(std::string_view name) noexcept {
    return name.size() <= kLastingNameChars && graph::valid_segment(name) &&
           !name.contains(kTenancySeparator);
}

/** @brief How a name was taken (@ref peer_names_t::give). */
enum class name_verdict_t : std::uint8_t {
    TAKEN,   /**< @brief The session has the name. */
    ILLEGAL, /**< @brief Not a lasting name (@ref valid_lasting_name); nothing changed. */
    IN_USE,  /**< @brief Another live session has it; nothing changed. */
    FULL,    /**< @brief No room for one more name; nothing changed. */
};

/**
 * @brief The lasting names of one listener's sessions: which name each live session has, and
 *        the names that wait for their device to return (RFC-0031 Amendment 1, #3513).
 *
 * One ENTRY per name. It holds the text and the session that has the name now, or none: the
 * name is then paused. A `permanent` subscription delivers to an entry and never to a session
 * (`graph::link_pair_t::named`), so a departure and a return change one word here and no
 * subscription. An entry nobody subscribes through is dropped at its session's departure.
 *
 * **An entry is named by an id** that has the shape of a peer handle and is never one: its
 * generation is 0. The id carries the entry's tenancy, so an id kept past the entry's reuse
 * names nothing.
 *
 * **A rename makes the old entry an alias of the new one.** The text of an entry in use never
 * changes, so a reader needs no lock, and every subscription follows the alias.
 *
 * **Threads.** Readers are lock-free and wait for nobody: the frame path asks here. Writers
 * (an admission, a departure, a rename, a permanent subscribe) take one mutex. A writer that
 * finds the table full asks the graph which paused names are still used, holding that mutex, so
 * no caller may hold a graph lock across a writer.
 *
 * Bounded by `config_t::kLastingNames`; the table and each entry are drawn from the router's
 * link source when first needed and returned by the destructor.
 */
class peer_names_t {
   public:
    /** @brief Whether some subscription still delivers through the entry @p id, made through it
     *         or through one that leads to it (@ref entry_of). */
    using in_use_fn_t = bool (*)(void* ctx, peer_handle_t id);
    /** @brief Asked before a name some subscriptions wait on is taken by a session that already
     *         has another: the entry waiting, and the one the session leaves. False refuses. */
    using joining_fn_t = function_ref_t<bool(peer_handle_t paused, peer_handle_t left)>;

    /**
     * @param src    Where the table and each entry are drawn from.
     * @param in_use Asked, for paused names, only when the table is full.
     * @param ctx    Handed back to @p in_use.
     */
    peer_names_t(mem::block_source_t& src, in_use_fn_t in_use, void* ctx) noexcept
        : src_(&src), in_use_(in_use), ctx_(ctx) {}
    peer_names_t(const peer_names_t&) = delete;
    peer_names_t& operator=(const peer_names_t&) = delete;
    /** @brief Return every block. No reader may be left. */
    ~peer_names_t() {
        table_t* const t = table_.load(std::memory_order_relaxed);
        if (t == nullptr) return;
        for (std::atomic<entry_t*>& at : t->at)
            if (entry_t* const e = at.load(std::memory_order_relaxed); e != nullptr)
                src_->release(e, sizeof(entry_t), alignof(entry_t));
        src_->release(t, sizeof(table_t), alignof(table_t));
    }

    /** @brief True iff @p p is an entry's id: no live handle, no epoch, and not "no peer". */
    [[nodiscard]] static constexpr bool is_id(peer_handle_t p) noexcept {
        return p.generation == 0 && p.index != 0;
    }

    /** @brief The entry @p p stands for: the one of the name that session @p p has, or the one an
     *         id leads to through a rename. Not valid and not an id when there is none. */
    [[nodiscard]] peer_handle_t entry_of(peer_handle_t p) const noexcept {
        const found_t f = is_id(p) ? follow(p) : holding(p);
        return f.e == nullptr ? peer_handle_t{} : handle(f.id);
    }

    /** @brief The session @p p delivers to: @p p itself, or for an entry's id the session that has
     *         the name now (not valid while the name is paused). */
    [[nodiscard]] peer_handle_t session_of(peer_handle_t p) const noexcept {
        return is_id(p) ? session_in(follow(p)) : p;
    }

    /** @brief The live session whose lasting name is @p name; not valid when none has it. */
    [[nodiscard]] peer_handle_t holder(std::string_view name) const noexcept {
        return session_in(named(name));
    }

    /**
     * @brief The lasting name @p p stands for, copied into @p out: that of session @p p, or of an
     *        entry's id. Empty when there is none.
     * @param out At least @ref kLastingNameChars characters.
     */
    [[nodiscard]] std::string_view name_of(peer_handle_t p, std::span<char> out) const noexcept {
        const found_t f = is_id(p) ? follow(p) : holding(p);
        if (f.e == nullptr) return {};
        text_t text;
        for (std::size_t i = 0; i < text.size(); ++i)
            text[i] = f.e->text[i].load(std::memory_order_acquire);
        // An entry reused under this read is another name, and @p p's is gone with it.
        if (!f.current()) return {};
        std::memcpy(out.data(), text.data(), sizeof(text));
        return {out.data(), length(text)};
    }

    /**
     * @brief Give session @p s the lasting name @p name, over the one it has.
     *
     * A paused name is taken up as it is, with every subscription that waits on it. The name the
     * session had stops resolving; subscriptions through it follow to the new one.
     * @param joining See @ref joining_fn_t; an arriving session has no other name to leave.
     */
    [[nodiscard]] name_verdict_t give(peer_handle_t s, std::string_view name,
                                      joining_fn_t joining = always) noexcept {
        if (!valid_lasting_name(name)) return name_verdict_t::ILLEGAL;
        const std::lock_guard lock(m_);
        entry_t* const old = holding(s).e;
        entry_t* e = named(name).e;
        if (e != nullptr) {
            const auto now = peer_handle_t::from_bits(e->session.load(std::memory_order_relaxed));
            // A holder in the slot @p s took over has left, its departure not yet told here.
            if (now.valid() && now != s && now.index != s.index) return name_verdict_t::IN_USE;
            if (e->kept && e != old && !joining(id(*e), old != nullptr ? id(*old) : s))
                return name_verdict_t::FULL;
        } else if ((e = make(name)) == nullptr) {
            return name_verdict_t::FULL;
        }
        e->session.store(s.bits(), std::memory_order_release);
        if (old == nullptr || old == e) return name_verdict_t::TAKEN;
        e->kept |= old->kept;  // what the old one's subscriptions were made through leads here
        // The aliases of the old entry move on first, so a reader follows one step, and none
        // of them ever leads to a dropped entry.
        const std::uint32_t was = old->id.load(std::memory_order_relaxed);
        const std::uint32_t to = e->id.load(std::memory_order_relaxed);
        each([was, to](entry_t& a) {
            if (a.alias.load(std::memory_order_relaxed) == was)
                a.alias.store(to, std::memory_order_release);
        });
        old->alias.store(to, std::memory_order_release);
        old->session.store(0, std::memory_order_release);
        if (!old->kept) drop(*old);
        return name_verdict_t::TAKEN;
    }

    /** @brief Session @p s has left: its name is paused, or dropped when no subscription was ever
     *         made through it. */
    void depart(peer_handle_t s) noexcept {
        if (table_.load(std::memory_order_acquire) == nullptr) return;
        const std::lock_guard lock(m_);
        entry_t* const e = holding(s).e;
        if (e == nullptr) return;
        e->session.store(0, std::memory_order_release);
        if (!e->kept) drop(*e);
    }

    /**
     * @brief The entry a `permanent` subscription is made through, kept from here on across its
     *        session's departures: that of session @p s, or, with no session given, that of
     *        @p name, which is made if it is new and waits for its first session.
     * Until @ref settle follows an id, no name gives way to another: the graph does not show the
     * subscription yet.
     * @return Its id; not an id when @p s has no lasting name, or there is no room.
     */
    [[nodiscard]] peer_handle_t keep(peer_handle_t s, std::string_view name) noexcept {
        const std::lock_guard lock(m_);
        entry_t* e = (s.valid() ? holding(s) : named(name)).e;
        if (e == nullptr && !s.valid() && valid_lasting_name(name)) e = make(name);
        if (e == nullptr) return {};
        e->kept = true;
        ++settling_;
        return id(*e);
    }
    /** @brief The subscription an id was answered for is in the graph, or was refused. */
    void settle() noexcept {
        const std::lock_guard lock(m_);
        --settling_;
    }

   private:
    // Text as whole words, so a reader racing a reuse reads atomics; unused bytes are 0, which no
    // segment contains.
    using text_t = std::array<std::uint32_t, kLastingNameChars / sizeof(std::uint32_t)>;
    // At least one, so a build with the names closed out still names the type.
    static constexpr std::size_t kEntries = std::max<std::size_t>(graph::kLastingNames, 1);
    static_assert(kEntries < 0xFFFF, "an entry's place, plus one, is 16 bits of its id");
    static constexpr std::uint32_t kPlaceMask = 0xFFFF;
    static constexpr std::uint32_t kTenancyStep = 0x10000;

    struct entry_t {
        /** @brief Who has the name, 0: paused. In the table, where one pass finds a session. */
        std::atomic<std::uint64_t>& session;
        /** @brief Tenancy above, place + 1 below; an id is current while it equals this. It moves
         *         when the entry is dropped and again when its next name is whole, so the id in
         *         between is never handed out and never has a session. */
        std::atomic<std::uint32_t> id{0};
        /** @brief The entry a rename moved this one's subscriptions to; 0: none. */
        std::atomic<std::uint32_t> alias{0};
        std::array<std::atomic<std::uint32_t>, std::tuple_size_v<text_t>> text{};
        bool kept = false; /**< @brief A subscription was made through it. Under `m_`. */
    };
    struct table_t {
        std::array<std::atomic<std::uint64_t>, kEntries> session{};
        std::array<std::atomic<entry_t*>, kEntries> at{};
    };

    /** @brief An entry and the id it was found by. What a reader takes from the entry holds only
     *         if the id is still @ref current afterwards; an id loaded later may be the next
     *         name's. */
    struct found_t {
        entry_t* e = nullptr;
        std::uint32_t id = 0;
        [[nodiscard]] bool current() const noexcept {
            return e != nullptr && e->id.load(std::memory_order_acquire) == id;
        }
    };

    [[nodiscard]] static peer_handle_t handle(std::uint32_t id) noexcept {
        return peer_handle_t{wire::pair_t{.index = id, .generation = 0}};
    }
    [[nodiscard]] static peer_handle_t id(const entry_t& e) noexcept {
        return handle(e.id.load(std::memory_order_acquire));
    }
    /** @brief The session that has the name of @p f now. */
    [[nodiscard]] static peer_handle_t session_in(found_t f) noexcept {
        if (f.e == nullptr) return {};
        const std::uint64_t s = f.e->session.load(std::memory_order_acquire);
        return f.current() ? peer_handle_t::from_bits(s) : peer_handle_t{};
    }
    static bool always_join(peer_handle_t, peer_handle_t) noexcept { return true; }
    static constexpr auto always = &always_join;
    [[nodiscard]] static std::size_t length(const text_t& text) noexcept {
        const char* const c = reinterpret_cast<const char*>(text.data());
        return static_cast<std::size_t>(std::find(c, c + sizeof(text), '\0') - c);
    }
    [[nodiscard]] static text_t packed(std::string_view name) noexcept {
        text_t text{};
        std::memcpy(text.data(), name.data(), std::min(name.size(), sizeof(text)));
        return text;
    }

    /** @brief Visit the entries in place order, until @p fn (when it answers) says stop. */
    template <class Fn>
    entry_t* each(Fn&& fn) const noexcept {
        table_t* const t = table_.load(std::memory_order_acquire);
        if (t == nullptr) return nullptr;
        for (std::atomic<entry_t*>& at : t->at) {
            entry_t* const e = at.load(std::memory_order_acquire);
            if (e == nullptr) break;  // entries fill the places in order and stay
            if constexpr (std::is_void_v<std::invoke_result_t<Fn&, entry_t&>>)
                fn(*e);
            else if (fn(*e))
                return e;
        }
        return nullptr;
    }
    /** @brief The entry of the name session @p s has. */
    [[nodiscard]] found_t holding(peer_handle_t s) const noexcept {
        table_t* const t = table_.load(std::memory_order_acquire);
        if (t == nullptr || !s.valid()) return {};
        const auto at = std::ranges::find(
            t->session, s.bits(), [](const auto& w) { return w.load(std::memory_order_acquire); });
        if (at == t->session.end()) return {};
        // A place whose word is set has its entry.
        entry_t* const e = t->at[static_cast<std::size_t>(at - t->session.begin())].load(
            std::memory_order_acquire);
        const std::uint32_t id = e->id.load(std::memory_order_acquire);
        // The session still there after the id was read: the id is the one of its name.
        return at->load(std::memory_order_acquire) == s.bits() ? found_t{e, id} : found_t{};
    }
    /** @brief The entry of @p name; a renamed one's old text names nothing. */
    [[nodiscard]] found_t named(std::string_view name) const noexcept {
        if (name.empty() || name.size() > kLastingNameChars) return {};
        std::uint32_t id = 0;
        entry_t* const e = each([&id, want = packed(name)](const entry_t& a) {
            id = a.id.load(std::memory_order_acquire);
            return a.alias.load(std::memory_order_acquire) == 0 &&
                   std::ranges::equal(want, a.text, {}, {}, [](const auto& w) {
                       return w.load(std::memory_order_acquire);
                   });
        });
        return {e, id};
    }
    /** @brief The entry id @p p leads to, through its alias; none once its entry was reused. */
    [[nodiscard]] found_t follow(peer_handle_t p) const noexcept {
        const found_t f = place(p.index);
        if (f.e == nullptr) return {};
        const std::uint32_t alias = f.e->alias.load(std::memory_order_acquire);
        return place(alias != 0 ? alias : p.index);
    }
    /** @brief The entry whose current id is @p id. */
    [[nodiscard]] found_t place(std::uint32_t id) const noexcept {
        table_t* const t = table_.load(std::memory_order_acquire);
        const std::size_t i = (id & kPlaceMask) - std::size_t{1};
        const found_t f{
            t != nullptr && i < kEntries ? t->at[i].load(std::memory_order_acquire) : nullptr, id};
        return f.current() ? f : found_t{};
    }
    /** @brief Empty @p e and move its id, so whatever still names it names nothing. */
    static void drop(entry_t& e) noexcept {
        e.id.fetch_add(kTenancyStep, std::memory_order_acq_rel);
        // After the id: a reader that saw a word stored from here on sees the id moved.
        std::atomic_thread_fence(std::memory_order_release);
        for (std::atomic<std::uint32_t>& w : e.text) w.store(0, std::memory_order_relaxed);
        e.alias.store(0, std::memory_order_release);
        e.kept = false;
    }
    /** @brief An entry for the new name @p name: an empty one, one more, or a paused one that no
     *         subscription uses any longer. Null when there is none. */
    [[nodiscard]] entry_t* make(std::string_view name) noexcept {
        entry_t* e =
            each([](const entry_t& a) { return a.text[0].load(std::memory_order_relaxed) == 0; });
        if (e == nullptr) e = grow();
        if (e == nullptr) {
            e = each([this](const entry_t& a) {
                return settling_ == 0 && a.session.load(std::memory_order_relaxed) == 0 &&
                       !in_use_(ctx_, id(a));
            });
            if (e == nullptr) return nullptr;
            drop(*e);
        }
        const text_t text = packed(name);
        for (std::size_t i = 0; i < text.size(); ++i)
            e->text[i].store(text[i], std::memory_order_release);
        e->id.fetch_add(kTenancyStep, std::memory_order_acq_rel);  // the name is whole
        return e;
    }
    /** @brief One more entry, in the next free place; null when full or refused. */
    [[nodiscard]] entry_t* grow() noexcept {
        table_t* t = table_.load(std::memory_order_relaxed);
        if (t == nullptr) {
            void* const raw = src_->try_alloc(sizeof(table_t), alignof(table_t));
            if (raw == nullptr) return nullptr;
            t = ::new (raw) table_t();
            table_.store(t, std::memory_order_release);
        }
        const auto free = std::ranges::find_if(t->at, [](const std::atomic<entry_t*>& at) {
            return at.load(std::memory_order_relaxed) == nullptr;
        });
        void* const raw =
            free != t->at.end() ? src_->try_alloc(sizeof(entry_t), alignof(entry_t)) : nullptr;
        if (raw == nullptr) return nullptr;
        const auto i = static_cast<std::size_t>(free - t->at.begin());
        auto* const e = ::new (raw) entry_t{.session = t->session[i]};
        e->id.store(static_cast<std::uint32_t>(i + 1), std::memory_order_relaxed);
        free->store(e, std::memory_order_release);
        return e;
    }

    std::atomic<table_t*> table_{nullptr};
    mem::block_source_t* src_;
    in_use_fn_t in_use_;
    void* ctx_;
    tr::mutex_t m_;
    std::uint32_t settling_ = 0; /**< @brief Ids kept and not yet settled. Under @ref m_. */
};

}  // namespace tr::net
