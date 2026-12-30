/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */

/**
 * @file
 * @brief A four-edge control loop with a test signal and a complete capture: everything but the
 *        pacing, which is the platform's. Page: docs/examples/control-loop.md.
 *
 * The host twin (control_loop.cpp) and the ESP-IDF app
 * (cpp/platform/esp-idf/examples/control_loop) include this file, so the loop exists once.
 *
 *     /loop/stimulus -> /loop/error -> /loop/drive -> /loop/response -> /loop/capture
 *
 * Each arrow is one callback edge, and the callback writes the next vertex by handle. The first
 * four vertices retain nothing. The last is a STREAM a second task drains.
 */
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <numbers>
#include <optional>
#include <span>
#include <utility>

#include "libtracer/core/batch.hpp"
#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/graph.hpp"
#include "libtracer/core/mem_borrowed.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/tlv_emit.hpp"

namespace control_loop {

/** @brief The pass period. The loop reads no clock: whoever calls `loop_t::pass` keeps to it. */
inline constexpr std::uint32_t kPassNs = 1'000'000;
/** @brief The pass period in seconds. */
inline constexpr double kPassSeconds = kPassNs * 1e-9;

// --- The test signal -------------------------------------------------------------------------

/** @brief Passes spent on one frequency: the first half settles, the second half is measured. */
inline constexpr std::uint32_t kDwell = 1000;
/** @brief The stepped sine, in whole cycles per dwell. Even, so half a dwell is whole cycles. */
inline constexpr std::array<std::uint32_t, 5> kCycles{2, 6, 10, 14, 30};
/** @brief The length of one run. */
inline constexpr std::uint32_t kPasses = kDwell * kCycles.size();
/** @brief The sine's amplitude. */
inline constexpr float kAmplitude = 0.25F;

/** @brief The sine's phase at pass @p k: the pass counter alone, reduced before it is scaled. */
[[nodiscard]] inline double phase(std::uint32_t k) {
    const std::uint32_t cycles = kCycles[(k / kDwell) % kCycles.size()];
    return 2.0 * std::numbers::pi * ((cycles * (k % kDwell)) % kDwell) / kDwell;
}

/** @brief The stimulus at pass @p k. A chirp or a PRBS is another function of @p k. */
[[nodiscard]] inline float stimulus(std::uint32_t k) {
    return kAmplitude * static_cast<float>(std::sin(phase(k)));
}

// --- The plant and the controller ------------------------------------------------------------

/** @brief The plant's natural frequency, rad/s (10 Hz). */
inline constexpr double kOmega = 2.0 * std::numbers::pi * 10.0;
/** @brief The plant's damping ratio. */
inline constexpr double kZeta = 0.3;
/** @brief The proportional gain. */
inline constexpr float kGain = 1.0F;
/** @brief The constant set point the stimulus is added to. */
inline constexpr float kSetPoint = 1.0F;

/**
 * @brief The simulated plant `w^2 / (s^2 + 2 z w s + w^2)`, stepped exactly over one pass with
 *        the drive held. On hardware this is the actuator write and the sensor read.
 */
class plant_t {
   public:
    /** @brief Derive the step matrix from @ref kOmega, @ref kZeta and the pass period. */
    plant_t() {
        const double a = kZeta * kOmega;
        const double wd = kOmega * std::sqrt(1.0 - kZeta * kZeta);
        const double decay = std::exp(-a * kPassSeconds);
        const double c = decay * std::cos(wd * kPassSeconds);
        const double s = decay * std::sin(wd * kPassSeconds) / wd;
        yy_ = static_cast<float>(c + a * s);
        yv_ = static_cast<float>(s);
        vy_ = static_cast<float>(-kOmega * kOmega * s);
        vv_ = static_cast<float>(c - a * s);
    }

    /** @brief Hold @p drive for one pass; the position at the end of it. */
    [[nodiscard]] float step(float drive) {
        const float off = y_ - drive;  // the state relative to where this drive settles
        y_ = drive + yy_ * off + yv_ * v_;
        v_ = vy_ * off + vv_ * v_;
        return y_;
    }

   private:
    float yy_, yv_, vy_, vv_; /**< @brief The step matrix. */
    float y_ = 0.0F;          /**< @brief Position. */
    float v_ = 0.0F;          /**< @brief Velocity. */
};

/**
 * @brief The closed loop's response from stimulus to response at @p w rad/s, from the
 *        continuous plant: nothing here is taken from @ref plant_t.
 *
 * The drive is a zero-order hold, the response is sampled one pass after the drive it answers,
 * and the controller sees the response of the pass before.
 */
[[nodiscard]] inline std::complex<double> expected_response(double w) {
    const std::complex<double> s{0.0, w};
    const std::complex<double> z = std::exp(s * kPassSeconds);
    const std::complex<double> hold = (1.0 - 1.0 / z) / (s * kPassSeconds);
    const std::complex<double> g =
        kOmega * kOmega / (s * s + 2.0 * kZeta * kOmega * s + kOmega * kOmega);
    const std::complex<double> forward = static_cast<double>(kGain) * z * hold * g;
    return forward / (1.0 + forward / z);
}

// --- Memory ----------------------------------------------------------------------------------

/** @brief A block source that counts what is drawn through it, and passes it on. */
class counting_source_t final : public tr::mem::block_source_t {
   public:
    /** @brief Count the draws from @p upstream, which outlives this source. */
    explicit counting_source_t(tr::mem::block_source_t& upstream) noexcept
        : block_source_t("control_loop"), upstream_(&upstream) {}

    [[nodiscard]] void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        draws_.fetch_add(1, std::memory_order_relaxed);
        return upstream_->try_alloc(bytes, align);
    }
    void release(void* p, std::size_t bytes, std::size_t align) noexcept override {
        upstream_->release(p, bytes, align);
    }
    [[nodiscard]] tr::mem::source_stats_t stats() const noexcept override {
        return upstream_->stats();
    }

    /** @brief Requests made so far, refused ones included. */
    [[nodiscard]] std::uint32_t draws() const noexcept {
        return draws_.load(std::memory_order_relaxed);
    }

   private:
    tr::mem::block_source_t* upstream_;
    std::atomic<std::uint32_t> draws_{0};
};

/**
 * @brief One stage's value, lent to the graph: a `VALUE` holding an `f32`, in the loop's own
 *        memory, behind one segment made at start-up.
 *
 * Every pass overwrites the same bytes. That is sound only because no vertex it is written to
 * retains it, and no callback keeps it past its own return.
 */
class lent_value_t {
   public:
    /** @brief Make the segment, from @p backend's source. False when that source refused. */
    [[nodiscard]] bool lend(tr::mem::borrowed_backend_t& backend) {
        tr::wire::store_header(bytes_, tr::wire::type_t::VALUE, {}, sizeof(float));
        tr::view::segment_ptr_t segment = tr::view::borrow_const(bytes_, backend);
        if (!segment) return false;
        view_ = tr::view::view_t::over(std::move(segment));
        return true;
    }

    /** @brief Overwrite the value; the view to write to the next vertex. */
    [[nodiscard]] const tr::view::view_t& set(float value) {
        tr::wire::store_le(std::span(bytes_).subspan(4), std::bit_cast<std::uint32_t>(value));
        return view_;
    }

   private:
    std::array<std::byte, 8> bytes_{};
    tr::view::view_t view_;
};

/** @brief The `f32` in a delivered `VALUE`. */
[[nodiscard]] inline float f32_of(const tr::graph::value_t& value) {
    return std::bit_cast<float>(
        tr::wire::load_le<std::uint32_t>(value.only().bytes().subspan(4, 4)));
}

// --- The loop --------------------------------------------------------------------------------

/** @brief Records the capture ring keeps: how far the drain may fall behind. */
inline constexpr std::uint32_t kDepth = 64;
/** @brief Records in a full batch, and how often the pass loop signals the drain. */
inline constexpr std::uint32_t kBatch = 16;
/** @brief Bytes of one capture record: `{u32 seq, f32 stimulus, f32 response}`. */
inline constexpr std::uint16_t kRecordBytes = 12;

/** @brief The five vertices, the four edges, and the state of the stages between them. */
class loop_t {
   public:
    /** @brief The loop's vertices, in a graph that draws every block from @p root. */
    explicit loop_t(tr::mem::block_source_t& root)
        : source_(root),
          graph_(source_),
          lender_(graph_.value_source(), tr::mem::mem_space_t::HOST),
          stages_{relay(0), relay(1), relay(2), relay(3)},
          capture_(graph_.register_vertex(
              tr::graph::path_t("/loop/capture"), tr::graph::role_t::STREAM, {},
              {.retention = tr::graph::retention_t::N, .depth = kDepth})) {}

    /** @brief Lend the four values and make the four edges. Once, before the first pass. */
    [[nodiscard]] bool wire() {
        using tr::graph::value_t;
        constexpr std::array<tr::graph::subscriber_fn_t, 4> kStages{
            [](void* loop, const value_t& v) { static_cast<loop_t*>(loop)->compare(f32_of(v)); },
            [](void* loop, const value_t& v) { static_cast<loop_t*>(loop)->control(f32_of(v)); },
            [](void* loop, const value_t& v) { static_cast<loop_t*>(loop)->actuate(f32_of(v)); },
            [](void* loop, const value_t& v) { static_cast<loop_t*>(loop)->capture(f32_of(v)); }};
        for (std::size_t i = 0; i < kStages.size(); ++i) {
            if (!values_[i].lend(lender_)) return false;
            if (!graph_.subscribe(tr::graph::path_t(kPaths[i]), kStages[i], this)) return false;
        }
        return true;
    }

    /** @brief One pass: inject the stimulus. The four edges run inside this one write. */
    void pass() {
        const std::uint32_t before = source_.draws();
        stimulus_ = stimulus(passes_);
        send(0, stimulus_);
        ++passes_;
        pass_draws_ += source_.draws() - before;
    }

    /** @brief The graph, for the drain. */
    [[nodiscard]] tr::graph::graph_t& graph() noexcept { return graph_; }
    /** @brief `/loop/capture`. */
    [[nodiscard]] tr::graph::vertex_handle_t capture_vertex() const noexcept { return capture_; }
    /** @brief The four loop vertices, in chain order. */
    [[nodiscard]] std::span<const tr::graph::vertex_handle_t> loop_vertices() const noexcept {
        return stages_;
    }
    /** @brief Passes run. */
    [[nodiscard]] std::uint32_t passes() const noexcept { return passes_; }
    /** @brief Writes the graph refused, on any vertex. */
    [[nodiscard]] std::uint32_t refused() const noexcept { return refused_; }
    /** @brief Blocks the passes drew for the capture record. */
    [[nodiscard]] std::uint32_t capture_draws() const noexcept { return capture_draws_; }
    /** @brief Blocks the passes drew for anything else: the four loop vertices. */
    [[nodiscard]] std::uint32_t loop_draws() const noexcept { return pass_draws_ - capture_draws_; }

   private:
    /** @brief The four loop vertices, in chain order. */
    static constexpr std::array<const char*, 4> kPaths{"/loop/stimulus", "/loop/error",
                                                       "/loop/drive", "/loop/response"};

    /** @brief Register loop vertex @p i, which delivers what is written to it and keeps nothing. */
    [[nodiscard]] tr::graph::vertex_handle_t relay(std::size_t i) {
        return graph_.register_vertex(tr::graph::path_t(kPaths[i]), tr::graph::role_t::STORED_VALUE,
                                      {}, {.retention = tr::graph::retention_t::NONE});
    }

    /** @brief Write @p value to loop vertex @p i by handle, from its own lent bytes. */
    void send(std::size_t i, float value) {
        if (!graph_.write(stages_[i], values_[i].set(value))) ++refused_;
    }

    /** @brief Edge 1, on `/loop/stimulus`: the error against the response of the last pass. */
    void compare(float injected) { send(1, kSetPoint + injected - response_); }
    /** @brief Edge 2, on `/loop/error`: the controller. */
    void control(float error) { send(2, kGain * error); }
    /** @brief Edge 3, on `/loop/drive`: the actuator write and the sensor read. */
    void actuate(float drive) {
        response_ = plant_.step(drive);
        send(3, response_);
    }

    // The capture is not one of the loop's stages: it takes a lock and it draws.
    /**
     * @brief Edge 4, on `/loop/response`: one record of this pass into the capture ring.
     *
     * The ring retains it, so the record owns its bytes and draws blocks. `assign` appends it
     * and delivers nothing: a `write` would deliver it here and leave the drain nothing.
     */
    void capture(float response) {
        const std::uint32_t before = source_.draws();
        std::array<std::byte, 4 + kRecordBytes> tlv{};
        const std::span<std::byte> out(tlv);
        tr::wire::store_header(out, tr::wire::type_t::VALUE, {}, kRecordBytes);
        tr::wire::store_le(out.subspan(4), passes_);
        tr::wire::store_le(out.subspan(8), std::bit_cast<std::uint32_t>(stimulus_));
        tr::wire::store_le(out.subspan(12), std::bit_cast<std::uint32_t>(response));
        const auto record = tr::view::over_bytes(tlv, graph_.value_backend());
        if (!record || !graph_.assign(capture_, *record)) ++refused_;
        capture_draws_ += source_.draws() - before;
    }

    // Declared in the order they depend on each other: the segments go back before their source.
    counting_source_t source_;
    tr::graph::graph_t graph_;
    tr::mem::borrowed_backend_t lender_;
    std::array<lent_value_t, 4> values_;
    std::array<tr::graph::vertex_handle_t, 4> stages_;
    tr::graph::vertex_handle_t capture_;
    plant_t plant_;
    float stimulus_ = 0.0F;
    float response_ = 0.0F;
    std::uint32_t passes_ = 0;
    std::uint32_t refused_ = 0;
    std::uint32_t pass_draws_ = 0;
    std::uint32_t capture_draws_ = 0;
};

// --- The capture's reader --------------------------------------------------------------------

/**
 * @brief The drain, for one lower-priority task: empties the capture ring into uniform batches
 *        and counts the records that are missing.
 *
 * The record's `seq` is the evidence. A ring at its depth drops its oldest record on the next
 * append and reports nothing, because a bounded history is what was declared.
 */
class drain_t {
   public:
    /** @brief A drain over @p loop's capture. Reserves all it needs; check @ref ok. */
    explicit drain_t(loop_t& loop)
        : graph_(&loop.graph()),
          vertex_(loop.capture_vertex()),
          records_(loop.graph().table_source()),
          ok_(records_.reserve(kDepth)) {}

    /** @brief False when the drain could not reserve its storage or a drain was refused. */
    [[nodiscard]] bool ok() const noexcept { return ok_; }
    /** @brief The `seq` the next record must carry. */
    [[nodiscard]] std::uint32_t next_seq() const noexcept { return next_seq_; }
    /** @brief Records missing between two that arrived. */
    [[nodiscard]] std::uint32_t lost() const noexcept { return lost_; }

    /**
     * @brief Take what the ring holds and hand it to @p sink as packed batches.
     *
     * A batch never spans a missing record, so its sample `i` is always `i` passes after its
     * base and @ref kPassNs is its whole description of time. Time 0 is pass 0.
     */
    template <class Sink>
    void drain(Sink&& sink) {
        const auto taken = graph_->drain_unflushed(vertex_, records_);
        ok_ = ok_ && taken.has_value();
        if (!taken) return;
        for (const tr::graph::value_ref_t& record : records_) {
            const std::span<const std::byte> body = record->only().bytes().subspan(4, kRecordBytes);
            const auto seq = tr::wire::load_le<std::uint32_t>(body);
            if (seq != next_seq_) {
                emit(sink);
                lost_ += seq - next_seq_;
            }
            if (count_ == 0) base_ = seq;
            std::copy(body.begin(), body.end(), block_.begin() + count_ * kRecordBytes);
            next_seq_ = seq + 1;
            if (++count_ == kBatch) emit(sink);
        }
        emit(sink);
        records_.clear();  // hands the retired records' blocks back
    }

   private:
    /** @brief Encode the pending records, if any, as one batch and hand it over. */
    template <class Sink>
    void emit(Sink& sink) {
        if (count_ == 0) return;
        const std::size_t n = tr::wire::encode_packed_batch(
            batch_, tr::wire::batch_carriage_t::STANDALONE, std::int64_t{base_} * kPassNs,
            kRecordBytes, std::span(block_).first(count_ * kRecordBytes));
        sink(std::span<const std::byte>(batch_).first(n));
        count_ = 0;
    }

    tr::graph::graph_t* graph_;
    tr::graph::vertex_handle_t vertex_;
    tr::mem::block_array_t<tr::graph::value_ref_t> records_;
    std::array<std::byte, kBatch * kRecordBytes> block_{};
    std::array<std::byte, tr::wire::packed_batch_wire_bytes(kBatch* kRecordBytes)> batch_{};
    std::uint32_t base_ = 0;
    std::uint32_t next_seq_ = 0;
    std::uint32_t lost_ = 0;
    std::uint32_t count_ = 0;
    bool ok_;
};

/** @brief The reader of the batches: the loop's frequency response, one bin per frequency. */
class analysis_t {
   public:
    /** @brief Add one batch. A record that does not decode, or whose time is not its `seq`,
     *         fails @ref ok. */
    void operator()(std::span<const std::byte> batch) {
        const auto node = tr::wire::tlv_node_t::over(batch);
        const auto view = node ? tr::wire::read_packed_batch(*node, kPassNs, kRecordBytes)
                               : std::optional<tr::wire::batch_view_t>{};
        ok_ = ok_ && view.has_value();
        if (!view) return;
        for (std::size_t i = 0; i < view->size(); ++i) {
            const std::span<const std::byte> r = view->sample(i);
            const auto seq = tr::wire::load_le<std::uint32_t>(r);
            ok_ = ok_ && view->sample_time_ns(i) == std::int64_t{seq} * kPassNs;
            add(seq, std::bit_cast<float>(tr::wire::load_le<std::uint32_t>(r.subspan(4, 4))),
                std::bit_cast<float>(tr::wire::load_le<std::uint32_t>(r.subspan(8, 4))));
        }
    }

    /** @brief True while every batch decoded and every record's time matched its `seq`. */
    [[nodiscard]] bool ok() const noexcept { return ok_; }
    /** @brief The measured response, stimulus to response, at frequency @p step. */
    [[nodiscard]] std::complex<double> response(std::size_t step) const {
        return response_[step] / stimulus_[step];
    }

   private:
    /** @brief Correlate one record with the sine it was driven by, once the loop has settled. */
    void add(std::uint32_t seq, float stimulus, float response) {
        if (seq >= kPasses || seq % kDwell < kDwell / 2) return;
        const std::complex<double> bin = std::polar(1.0, -phase(seq));
        stimulus_[seq / kDwell] += static_cast<double>(stimulus) * bin;
        response_[seq / kDwell] += static_cast<double>(response) * bin;
    }

    std::array<std::complex<double>, kCycles.size()> stimulus_{};
    std::array<std::complex<double>, kCycles.size()> response_{};
    bool ok_ = true;
};

// --- The verdict -----------------------------------------------------------------------------

/** @brief How far the measured response may be from @ref expected_response, relative. */
inline constexpr double kTolerance = 0.005;

/** @brief Whether the capture holds every pass: the run is worth reading only if it does. */
[[nodiscard]] inline bool complete(const loop_t& loop, const drain_t& drain) {
    return drain.ok() && loop.refused() == 0 && drain.lost() == 0 &&
           drain.next_seq() == loop.passes();
}

/** @brief Print one finished run and judge it. */
[[nodiscard]] inline bool report(const loop_t& loop, const drain_t& drain,
                                 const analysis_t& analysis) {
    bool ok = complete(loop, drain) && analysis.ok();
    std::printf("capture: %u passes, %u records lost, %u writes refused: %s\n",
                static_cast<unsigned>(loop.passes()),
                static_cast<unsigned>(drain.lost() + loop.passes() - drain.next_seq()),
                static_cast<unsigned>(loop.refused()), ok ? "complete" : "NOT VALID");
    std::printf("blocks drawn: %u on the four loop vertices, %u on the capture\n",
                static_cast<unsigned>(loop.loop_draws()),
                static_cast<unsigned>(loop.capture_draws()));
    ok = ok && loop.loop_draws() == 0;
    if (!ok) return false;
    for (std::size_t i = 0; i < kCycles.size(); ++i) {
        const double hz = kCycles[i] / (kDwell * kPassSeconds);
        const std::complex<double> want = expected_response(2.0 * std::numbers::pi * hz);
        const std::complex<double> got = analysis.response(i);
        const bool near = std::abs(got - want) <= kTolerance * std::abs(want);
        std::printf("%4.0f Hz: gain %.4f, expected %.4f; phase %7.2f deg, expected %7.2f: %s\n", hz,
                    std::abs(got), std::abs(want), std::arg(got) * 180.0 / std::numbers::pi,
                    std::arg(want) * 180.0 / std::numbers::pi, near ? "ok" : "FAIL");
        ok = ok && near;
    }
    return ok;
}

}  // namespace control_loop
