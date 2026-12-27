/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * RFC-0014 §4 S5 — the link-liveness engine's body (#492). See self_heal_link.hpp for
 * the state machine; this file is the concurrency: no thread of its own (#2304), one driving
 * thread at a time that dials and publishes in order, a corpse list that keeps socket
 * destruction (a recv-thread join) off the notifier thread, and a generation stamp that
 * keeps a stale corpse's late down-report from killing a healed successor. Nothing waits on
 * a timer: an event or the application's `now` releases each attempt.
 */

#include "libtracer/common/self_heal_link.hpp"

#include <cassert>
#include <optional>
#include <utility>

#include "libtracer/core/frame.hpp"
#include "libtracer/core/park.hpp"
#include "libtracer/core/sync.hpp"
#include "libtracer/platform/wait.hpp"

namespace tr::net {

// The module gate (#1470), the same shape `transport_can.cpp` states for `kBusLinks`: this
// TU IS the link-liveness engine, so a build that bound the module out and then compiled it
// anyway has its two selectors disagreeing. Say so here rather than shipping 4.3 KB of
// unreachable flash. `false` is the default since v0.17.0 (#1670), so the likelier mistake is
// now an opt-in that set only the TU switch: the message names both halves.
static_assert(kSelfHealLinks,
              "self_heal_link.cpp is compiled on a build whose config binds "
              "kSelfHealLinks = false (the default since v0.17.0). To opt in, bind "
              "`static constexpr bool kSelfHealLinks = true;` in libtracer/config_override.hpp; "
              "otherwise turn LIBTRACER_SELF_HEAL_LINKS (CMake) OFF so the TU is dropped too. "
              "The ESP-IDF CONFIG_LIBTRACER_SELF_HEAL_LINKS sets both.");

using wire::tlv_node_t;

namespace {

/** @brief The connection whose frame this thread is delivering, and the engine it belongs to:
 *         what `link_epoch` answers inside a receive callback. */
struct delivering_t {
    const void* engine = nullptr;
    std::uint32_t epoch = 0;
};
thread_local delivering_t t_delivering{};

/** @brief Marks the calling thread as delivering a frame of one connection for its lifetime.
 *         The previous mark comes back after it, for a delivery made inside another. */
class delivering_scope_t {
   public:
    delivering_scope_t(const void* engine, std::uint32_t epoch) noexcept : saved_(t_delivering) {
        t_delivering = {.engine = engine, .epoch = epoch};
    }
    ~delivering_scope_t() { t_delivering = saved_; }
    delivering_scope_t(const delivering_scope_t&) = delete;
    delivering_scope_t& operator=(const delivering_scope_t&) = delete;

   private:
    delivering_t saved_;
};

/** @brief The handle of epoch @p epoch: never a session slot's (`link_epoch_t::kIndex`). */
peer_handle_t epoch_handle(std::uint32_t epoch) noexcept {
    return peer_handle_t{wire::pair_t{.index = link_epoch_t::kIndex, .generation = epoch}};
}

}  // namespace

self_heal_link_t::self_heal_link_t(transport_factory_t factory, conn_settings_t settings,
                                   std::span<const std::byte> raw_config, bool inner_delivers_ropes,
                                   mem::block_source_t& src)
    : factory_(factory),
      // Defaults resolved ONCE, at bind time, so the factory and every wait in this file
      // read the same effective values (RFC-0014 §4: config overrides the engine's own
      // defaults; 0/absent means "the engine's default", never "no bound").
      settings_([&] {
          conn_settings_t s = settings;
          if (s.backoff_ms == 0) s.backoff_ms = kDefaultBackoffMs;
          if (s.connect_timeout_ms == 0) s.connect_timeout_ms = kDefaultConnectTimeoutMs;
          return s;
      }()),
      raw_config_(raw_config),
      inner_ropes_(inner_delivers_ropes),
      src_(src) {}

self_heal_link_t::~self_heal_link_t() {
    assert(!on_callback_thread() && "a link's destructor runs off every callback thread");
    stop();
    // The one free (#2815). Every call into the engine has returned by now: a send routed by a
    // frame because the engine is freed where no frame can reach it, and one made directly
    // because the application lets it return first (the lifetime contract in the header). So
    // every socket is destroyed here, before the engine goes (#2288, #2813). `stop` joined nothing,
    // so a receive thread may still be inside a heal dial it began before the stop. Destroying its
    // socket joins it, and the dial parks the socket it built before that join returns (see
    // `attempt_locked`). So the list is swapped out under `m_`, and destroyed with `m_`
    // released (a parking thread takes `m_`), until a swap comes back empty. No dial begins
    // once `stop_` is set (`drive_locked`), so the loop ends.
    for (;;) {
        sock_t* dead = nullptr;
        {
            const std::lock_guard l(m_);
            dead = std::exchange(corpses_, nullptr);
        }
        if (dead == nullptr) break;
        (void)drop_corpses(dead, true);
    }
}

void self_heal_link_t::shut_down() { stop(); }

void self_heal_link_t::set_liveness_publisher(liveness_publish_fn_t fn) {
    const std::lock_guard l(m_);
    publish_ = fn;
}

void self_heal_link_t::set_session_down_notifier(session_down_fn_t fn, void* ctx) noexcept {
    const std::lock_guard l(m_);
    down_fn_ = fn;
    down_ctx_ = ctx;
}

peer_handle_t self_heal_link_t::link_epoch() const noexcept {
    return t_delivering.engine == this ? epoch_handle(t_delivering.epoch) : peer_handle_t{};
}

std::optional<link_state_t> self_heal_link_t::born() {
    std::unique_lock l(m_);
    born_ = true;
    // The owner wrote the state this thread was handed: the seat it kept comes back.
    if (driver_ == detail::this_thread_id()) driver_ = {};
    // A demand that came before the birth write was answered and recorded; it dials now.
    return drive_locked(l, true);
}

void self_heal_link_t::sock_ref_t::reset() noexcept {
    sock_t* const s = s_;
    s_ = nullptr;
    if (s == nullptr) return;
    const std::uint32_t was = s->refs.fetch_sub(1, std::memory_order_acq_rel);
    // The engine's destructor waits for the list's hold to be the last (see drop_corpses).
    if (was == (sock_t::kHoldWaiting | 2U)) park_wake(s->refs);
    if (was != 1) return;
    // The last hold: no send or receive counts on the socket any more, so what it shed after
    // its retirement joins the engine's tally before it goes. The engine is alive here: the
    // last hold is the corpse list's, which its sweep or its destructor drops.
    s->self->fold(*s);
    mem::drop_in(*s->src, s);  // destroys the socket first: joins its receive thread
}

void self_heal_link_t::fold(sock_t& s) noexcept {
    const transport_drop_stats_t now = s.link->drop_stats();
    engine_drops_.count_dropped_rx(now.dropped_rx - s.folded.dropped_rx);
    engine_drops_.count_malformed_rx(now.malformed_rx - s.folded.malformed_rx);
    engine_drops_.count_dropped_tx(now.dropped_tx - s.folded.dropped_tx);
    s.folded = now;
}

void self_heal_link_t::park_locked(sock_ref_t dead) noexcept {
    sock_t* const s = dead.detach();
    if (s == nullptr) return;
    // The socket's drops stay the link's (#2788, #2816): its tally joins the engine's as it
    // leaves `inner_`, under `m_`, so a re-dial does not reset them. What it still sheds is
    // added when its last hold goes (`sock_ref_t::reset`).
    fold(*s);
    s->next_corpse = corpses_;
    corpses_ = s;
}

self_heal_link_t::sock_t* self_heal_link_t::drop_corpses(sock_t* head, bool all) noexcept {
    sock_t* kept = nullptr;
    while (head != nullptr) {
        sock_t* const next = head->next_corpse;
        // Shut down before the list lets go: no new receive starts (#2288).
        head->link->shut_down();
        // The list's hold is the last one to go. A corpse is out of `inner_`, so no new hold
        // is taken on it: when the count is one, this release destroys it, here. Otherwise
        // another hold is still out, and the list keeps it for a later reap or the destructor.
        // That hold is one of the engine's own threads' (mainly a dial in flight closing the
        // socket it built, `close_locked`) or a send's. The destructor (@p all) waits for the
        // hold to go: the socket is then destroyed here, while the engine lives, and a receive
        // already running on it finishes against a live engine (#2813). The wait covers only
        // the time the hold is held, not a whole call, so it does not make destroying the
        // engine during a send safe: every send returns first (the header's lifetime note).
        if (all) {
            std::uint32_t r = head->refs.fetch_or(sock_t::kHoldWaiting, std::memory_order_acquire);
            while ((r & ~sock_t::kHoldWaiting) != 1) {
                park_wait(head->refs, r | sock_t::kHoldWaiting, std::memory_order_acquire);
                r = head->refs.load(std::memory_order_acquire);
            }
            head->refs.store(1, std::memory_order_relaxed);
        }
        if (head->refs.load(std::memory_order_acquire) == 1) {
            sock_ref_t{head}.reset();
        } else {
            head->next_corpse = kept;
            kept = head;
        }
        head = next;
    }
    return kept;
}

void self_heal_link_t::keep_corpses(sock_t* kept) noexcept {
    // Back on the list: the next reap or the destructor frees them.
    while (kept != nullptr) {
        sock_t* const next = kept->next_corpse;
        kept->next_corpse = corpses_;
        corpses_ = kept;
        kept = next;
    }
}

link_state_t self_heal_link_t::state() const {
    const std::lock_guard l(m_);
    return state_;
}

bool self_heal_link_t::link_up() const noexcept {
    const std::lock_guard l(m_);
    return state_ == link_state_t::UP;
}

transport_drop_stats_t self_heal_link_t::drop_stats() const noexcept {
    // Both read under `m_`, which a retirement's fold holds too, so a socket's counts are never
    // in both or in neither. A link's drop_stats takes no lock.
    const std::lock_guard l(m_);
    transport_drop_stats_t stats = inner_ ? inner_->link->drop_stats() : transport_drop_stats_t{};
    const transport_drop_stats_t engine = engine_drops_.snapshot();
    stats.dropped_rx += engine.dropped_rx;
    stats.malformed_rx += engine.malformed_rx;
    stats.dropped_tx += engine.dropped_tx;
    return stats;
}

std::uint64_t self_heal_link_t::sweep(std::uint64_t now, std::uint64_t deadline) {
    sweep_t sw{.now = now, .deadline = deadline};
    sock_ref_t s;
    {
        std::unique_lock l(m_);
        clocked_ = true;  // from here on the app's `now`, not traffic, spaces the retries
        // The engine's one timed step, on the app's clock (#2304). A stamp is live only while
        // its wait is: a dial in flight past `connect_timeout` is abandoned as a failed one,
        // and a heal past `backoff` dials.
        if (retry_at_ != 0 && now >= retry_at_) {
            retry_at_ = 0;
            if (inner_) {
                lose_locked();
            } else {
                attempt_due_ = true;
            }
        }
        (void)drive_locked(l, false);
        // The first call that finds a wait stamps its end, and answers it until it is due: a
        // dial in flight waits `connect_timeout` (#2857), a heal with no socket `backoff`. So
        // a pending reconnect always answers a time strictly after `now`.
        if (state_ == link_state_t::RECONNECTING || (inner_ && state_ != link_state_t::UP)) {
            if (retry_at_ == 0)
                retry_at_ = now + (inner_ ? settings_.connect_timeout_ms : settings_.backoff_ms);
            sw.due(retry_at_);
        }
        // The application's thread is where a dead socket's destruction may wait (#2304).
        if (!on_callback_thread()) reap_locked(l);
        s = inner_;
    }
    if (s) sw.due(s->link->sweep(now, deadline));
    return sw.next;
}

std::optional<link_state_t> self_heal_link_t::acquire() {
    std::unique_lock l(m_);
    if (stop_) return {};
    ++refs_;
    // A standing binding demands reachability: kick the link toward UP without blocking the
    // caller (the §4 "bring it up and wait" verb is `await` on the vertex).
    demand_locked();
    return drive_locked(l, true);
}

std::optional<link_state_t> self_heal_link_t::release() {
    std::unique_lock l(m_);
    if (refs_ == 0) return {};  // unbalanced release: ignored, never underflows
    // §4: refcount → 0 → close socket, go dormant, stop retrying. An UP socket or a dial in
    // flight (#2857) is closed now; a heal or a due dial with no socket stops, and a dial
    // another thread is building finds the link DORMANT when it returns, and parks its
    // socket (`attempt_locked`).
    if (--refs_ != 0 || state_ == link_state_t::DORMANT) return {};
    live_gen_ = 0;
    attempt_due_ = false;  // a retry released before the heal came up is stale
    redial_ = false;
    retry_at_ = 0;  // and so is any wait on the app's clock
    set_state_locked(link_state_t::DORMANT);
    if (inner_) departed_ = inner_->epoch;  // reported by `born`, with the owner's lock down
    close_locked(l, std::move(inner_));
    return drive_locked(l, true);
}

void self_heal_link_t::stop() {
    // The disarm every link makes (#2813): nothing here waits and nothing is freed, on any
    // thread, a socket's own included. The live socket joins the corpses, so every socket leaves
    // the same way: shut down here, while the engine is alive, and freed by the reap in `sweep`
    // or by the destructor. Shut down with `m_` RELEASED: a socket may report down at once, and
    // its report takes `m_`.
    sock_t* dead = nullptr;
    std::uint32_t departed = 0;
    session_down_fn_t down = nullptr;
    void* down_ctx = nullptr;
    {
        const std::lock_guard l(m_);
        stop_ = true;
        // The live connection departs here, or one a driver had not reported yet: no driver
        // runs once `stop_` is set. Never both, as no dial starts while one is owed.
        departed = inner_ ? inner_->epoch : departed_;
        departed_ = 0;
        down = down_fn_;
        down_ctx = down_ctx_;
        park_locked(std::move(inner_));
        dead = std::exchange(corpses_, nullptr);
        live_gen_ = 0;
        state_ = link_state_t::DORMANT;  // terminal resting value; nothing publishes it
    }
    for (sock_t* s = dead; s != nullptr; s = s->next_corpse) s->link->shut_down();
    if (departed != 0) down(down_ctx, epoch_handle(departed), {}, 0);
    const std::lock_guard l(m_);
    keep_corpses(dead);
}

void self_heal_link_t::send(std::span<const std::byte> frame) {
    const std::span<const std::byte> one[1] = {frame};
    send(std::span<const std::span<const std::byte>>(one));
}

void self_heal_link_t::send(std::span<const std::span<const std::byte>> iov) { send_to(0, iov); }

void self_heal_link_t::send(std::span<const std::span<const std::byte>> head,
                            const graph::value_t& value, const graph::delivery_lane_t& lane) {
    send_to(0, head, value, lane);
}

void self_heal_link_t::send_on(std::uint64_t to, std::span<const std::span<const std::byte>> iov) {
    send_to(to, iov);
}

void self_heal_link_t::send_to(std::uint64_t reply_to,
                               std::span<const std::span<const std::byte>> iov) {
    if (const sock_ref_t s = ready_socket(reply_to)) {
        s->link->send(iov);
        return;
    }
    engine_drops_.count_dropped_tx();
}

void self_heal_link_t::send_to(std::uint64_t to, std::span<const std::span<const std::byte>> head,
                               const graph::value_t& value, const graph::delivery_lane_t& lane) {
    // The whole delivery, unchanged (#2238): the inner link picks the vertex's ring from the
    // lane and keeps the value by reference. The base lowering would flatten it onto the
    // inner link's control lane.
    if (const sock_ref_t s = ready_socket(to)) {
        s->link->send(head, value, lane);
        return;
    }
    engine_drops_.count_dropped_tx();
}

self_heal_link_t::sock_ref_t self_heal_link_t::ready_socket(std::uint64_t to) {
    // The connection the token names; 0 is the connection now.
    const std::uint32_t want = peer_handle_t::from_bits(to).generation;
    std::unique_lock l(m_);
    if (stop_) return {};
    // A state a refused publish left owed goes out first: a socket already up at adoption
    // sends no up report that would carry it.
    if (owed_ != kNothingOwed) (void)drive_locked(l, false);
    if (stop_) return {};
    // A frame for a connection that has gone is dropped, and kicks nothing: no dial brings
    // that connection back.
    if (want != 0 && (!inner_ || inner_->epoch != want)) return {};
    if (state_ == link_state_t::UP && inner_) return inner_;
    // Every other state is link-down, answered at once (RFC-0014 Amendment 5): the op never
    // waits, its frame is the caller's counted drop, and the link is kicked toward UP: the
    // dial starts here and concludes on the wait. A caller that must bring the link up and
    // wait awaits `up` on the connection vertex. The driver's own publish fan-out never kicks:
    // a subscriber of this link's liveness routed through this link would otherwise re-dial
    // the link it just put to rest, or retry it in a loop.
    if (detail::this_thread_id() == driver_) return {};
    demand_locked();
    (void)drive_locked(l, false);
    return {};
}

void self_heal_link_t::demand_locked() {
    // A DORMANT link dials on demand (Amendment 5). A RECONNECTING one retries on the event only
    // while no app clock drives it (#2304): once `sweep` has run, its `now` spaces the attempts
    // by `backoff`, and traffic must not bypass that. DIALING is already driving toward UP.
    if (state_ != link_state_t::DORMANT && (state_ != link_state_t::RECONNECTING || clocked_))
        return;
    // A dial in flight (#2857) is this attempt already: a failure of it retries at once.
    if (inner_) {
        redial_ = true;
        return;
    }
    attempt_due_ = true;
    retry_at_ = 0;  // an attempt released off the app's clock: the next wait is stamped afresh
    // dormant → dialing: the demand dial (first-ever or resumed), §4. Published before the
    // dial starts, so `DIALING` always shows.
    if (state_ == link_state_t::DORMANT) set_state_locked(link_state_t::DIALING);
}

void self_heal_link_t::set_state_locked(link_state_t s) noexcept {
    state_ = s;
    if (owed_ == kNothingOwed) owed_ = s;
}

void self_heal_link_t::close_locked(std::unique_lock<tr::mutex_t>& l, sock_ref_t dead) {
    if (!dead) return;
    // A hold of our own across the unlock: the list's hold stays the last (see `sock_ref_t`).
    const sock_ref_t closing = dead;
    park_locked(std::move(dead));
    l.unlock();
    closing->link->shut_down();  // waits for no thread, on any thread (#2813)
    l.lock();
}

std::optional<link_state_t> self_heal_link_t::drive_locked(std::unique_lock<tr::mutex_t>& l,
                                                           bool hand_out) {
    // A thread that finds the engine driven, this one included (a publish's fan-out, or the
    // owner's write of a state it was handed), leaves what it released to the driver's loop.
    if (!born_ || driver_ != detail::thread_id_t{}) return {};
    driver_ = detail::this_thread_id();
    bool may_publish = true;
    while (!stop_) {
        // Publish first, so each state goes out before the dial it released. The state after
        // it, if `state_` has moved on, is owed next.
        if (owed_ != kNothingOwed && may_publish) {
            const link_state_t s = std::exchange(owed_, owed_ == state_ ? kNothingOwed : state_);
            if (hand_out) return s;  // the owner writes it, then `born` gives the seat back
            // With `m_` RELEASED: the write fans out to subscribers under graph locks, and a
            // subscriber edge routed through THIS link re-enters `send` (which takes `m_`).
            // It delivers the link's callbacks (liveness subscribers): a removal made from one
            // waits for nothing.
            const liveness_publish_fn_t fn = publish_;
            l.unlock();
            bool done = false;
            {
                const callback_thread_scope_t delivering;
                done = fn(s);
            }
            l.lock();
            // Refused on this thread (it holds the owner's lock): kept first, for the next
            // driver, as the dial's own report.
            if (!done) owed_ = s;
            may_publish = done;
            continue;
        }
        // A departed connection is reported next, as `transport_t`'s session departure, and
        // before the next dial, so the one slot is free for that dial's own. With `m_` RELEASED,
        // as the publish above: its eviction gives back link holds, which take the owner's lock.
        // So the owner's calls under that lock never get here with one owed: a departure they
        // make (`release`) owes a state, which they hand out first, and `born` reports it.
        // `RECONNECTING` is published before this eviction: safe, as both precede any delivery
        // on the next connection.
        if (departed_ != 0) {
            const peer_handle_t gone = epoch_handle(std::exchange(departed_, 0));
            const session_down_fn_t fn = down_fn_;
            void* const ctx = down_ctx_;
            l.unlock();
            fn(ctx, gone, {}, 0);
            l.lock();
            continue;
        }
        // An attempt is due only with no socket: a demand or the app's `now` remembers itself
        // in `redial_` while a dial is in flight, and the adoption folds in one made during
        // the build (#2857). A failed attempt heals only under a standing binding, forever
        // (§4: no attempt cap, no terminal state); a lone one-shot's failed dial re-dormants
        // with NO retry.
        if (!attempt_due_ || inner_) break;
        attempt_due_ = false;
        if (!attempt_locked(l) && !stop_)
            set_state_locked(refs_ > 0 ? link_state_t::RECONNECTING : link_state_t::DORMANT);
    }
    driver_ = {};
    return {};
}

void self_heal_link_t::reap_locked(std::unique_lock<tr::mutex_t>& l) {
    sock_t* const dead = std::exchange(corpses_, nullptr);
    l.unlock();
    sock_t* const kept = drop_corpses(dead);  // joins receive threads — hence outside `m_`
    l.lock();
    keep_corpses(kept);
}

bool self_heal_link_t::wire_socket(sock_t& sock) {
    // The engine's own sinks forward into `rx_` — whatever receiver the router installed
    // on the ENGINE at add_child dispatches from there, so the registry wiring is done
    // once and every healed socket inherits it. Down-notifier before start_receiving,
    // same bring-up discipline as make_connection (#1025).
    if (sock.link->delivers_ropes()) {
        sock.link->set_rope_receiver(
            [](void* c, view::rope_t frame) {
                auto* const s = static_cast<sock_t*>(c);
                const delivering_scope_t delivering(s->self, s->epoch);
                s->self->engine_drops_.count_dropped_rx(
                    static_cast<std::size_t>(!s->self->rx_.deliver_rope(std::move(frame))));
            },
            &sock);
    } else {
        sock.link->set_receiver(
            [](void* c, std::span<const std::byte> frame) {
                auto* const s = static_cast<sock_t*>(c);
                const delivering_scope_t delivering(s->self, s->epoch);
                s->self->rx_.deliver_borrowed(frame);
            },
            &sock);
    }
    const bool went_down = sock.link->set_link_state_notifier(
        [](void* c, bool up) {
            auto* const s = static_cast<sock_t*>(c);
            if (up) {
                s->self->on_socket_up(*s);
                return;
            }
            // Marked before the engine's lock: an adoption the report raced still sees it.
            s->went_down.store(true, std::memory_order_release);
            s->self->on_socket_down(*s);
        },
        &sock);
    // A receive that could not start (#2288: its stack refused) is a socket dead on arrival:
    // the same failed attempt as a went-down, retried on the engine's backoff.
    return !sock.link->start_receiving() || went_down;
}

void self_heal_link_t::on_socket_down(sock_t& sock) {
    std::unique_lock l(m_);
    // A corpse's late report (its recv thread firing after a heal already replaced it)
    // must not kill the healthy successor: only the LIVE generation's loss transitions.
    if (stop_ || sock.gen != live_gen_ || !inner_) return;
    lose_locked();
    (void)drive_locked(l, false);
}

void self_heal_link_t::lose_locked() {
    const bool was_up = state_ == link_state_t::UP;
    departed_ = inner_->epoch;  // reported by the driver, before the heal's next dial
    park_locked(std::move(inner_));
    live_gen_ = 0;
    // Loss while in use → self-heal (refcount > 0); loss with nothing bound → dormant,
    // no background retry (§4). State flips HERE so ops fail fast immediately. The loss is
    // the event that releases the heal's first attempt, dialed by the caller; later ones wait
    // for `backoff` on the app's clock, or for the next event when no clock drives the link
    // (#2304). A dial that failed before it came up (#2857), or that the app's clock
    // abandoned, is a failed attempt, and waits like one.
    set_state_locked(refs_ > 0 ? link_state_t::RECONNECTING : link_state_t::DORMANT);
    attempt_due_ = refs_ > 0 && (was_up || redial_);
    redial_ = false;
    retry_at_ = 0;
}

void self_heal_link_t::on_socket_up(sock_t& sock) {
    std::unique_lock l(m_);
    // Only the live dial's up counts; one before its adoption is read off the socket there.
    if (stop_ || sock.gen != live_gen_ || !inner_ || state_ == link_state_t::UP) return;
    set_state_locked(link_state_t::UP);
    redial_ = false;
    retry_at_ = 0;  // the dial's `connect_timeout` wait ends
    (void)drive_locked(l, false);
}

bool self_heal_link_t::attempt_locked(std::unique_lock<tr::mutex_t>& l) {
    l.unlock();
    // Validate the stored config bytes fresh per attempt and read them in place (the node
    // borrows raw_config_, which outlives it); the factory re-parses its kind-private keys
    // from it exactly as it would at an eager creation.
    std::optional<tlv_node_t> cfg;
    if (!raw_config_.empty()) {
        if (auto node = tlv_node_t::over(raw_config_)) cfg = *node;
    }
    const tlv_node_t* cfg_ptr = cfg ? &*cfg : nullptr;
    auto built = factory_(settings_, cfg_ptr, src_);
    sock_ref_t sock;
    bool went_down = false;  // the socket died before its notifier was in: a failed attempt
    // A refused record is a failed attempt, as a refused socket is: the link it would have
    // named is destroyed with `built` and the engine retries on its backoff.
    if (built) sock = sock_ref_t(mem::make_in<sock_t>(src_));
    if (sock) {
        sock->link = std::move(*built);
        sock->self = this;
        sock->src = &src_;
        sock->gen = gen_ctr_.fetch_add(1, std::memory_order_relaxed) + 1;
        sock->epoch = draw_generation();
        // Sinks + notifier + start, BEFORE the socket is adopted: a kind whose receive
        // thread starts in its constructor is already draining, and the sinks route into
        // this engine's rx_, which the router wired at add_child — frames have somewhere
        // to land from the first instant (#1025).
        went_down = wire_socket(*sock.get());
    }
    l.lock();
    // Torn down concurrently, released to dormant meanwhile, or already dead: the just-built
    // socket is a corpse, closed now and destroyed by the reap outside m_, never adopted.
    if (stop_ || went_down || state_ == link_state_t::DORMANT ||
        (sock && sock->went_down.load(std::memory_order_acquire))) {
        close_locked(l, std::move(sock));
        return false;
    }
    if (!sock) return false;
    inner_ = std::move(sock);
    live_gen_ = inner_->gen;
    // An event that arrived while this dial was being built is remembered, as `demand_locked`
    // remembers one after it (#2857): a failure of this dial retries once, at once. A socket
    // already up (its up came before adoption, which `on_socket_up` let pass) is UP now; one
    // still connecting keeps its state, DIALING or RECONNECTING, until it reports.
    redial_ = attempt_due_;
    attempt_due_ = false;
    retry_at_ = 0;  // its `connect_timeout` is stamped by the next `sweep`
    if (inner_->link->link_up()) set_state_locked(link_state_t::UP);
    return true;
}

}  // namespace tr::net
