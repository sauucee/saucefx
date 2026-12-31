#pragma once

#include "fxpw.h"
#include <atomic>
#include <chrono>
#include <cstdint>

namespace saucefx {
using GapCount = std::uint64_t;
static_assert(std::atomic<GapCount>::is_always_lock_free);

inline GapCount gap_now_ns() noexcept
{
	return std::chrono::duration_cast<std::chrono::nanoseconds>(
		std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct GapEvent {
	const char *kind; // static literal
	GapCount ns, observed, enqueued, rendered, frames;
};

// Separate SPSC queues: capture process, render process and PW loop/worker.
// Publish only complete records; never overwrite an unread slot or retry.
struct GapQueue {
	static constexpr unsigned capacity = 256;
	std::atomic<GapCount> lost{0};

	void push(const GapEvent &e) noexcept
	{
		const auto w = write.load(std::memory_order_relaxed);
		if (w - read.load(std::memory_order_acquire) == capacity) {
			lost.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		slots[w % capacity] = e;
		write.store(w + 1, std::memory_order_release);
	}

	bool pop(GapEvent &e) noexcept
	{
		const auto r = read.load(std::memory_order_relaxed);
		if (r == write.load(std::memory_order_acquire))
			return false;
		e = slots[r % capacity];
		read.store(r + 1, std::memory_order_release);
		return true;
	}

private:
	GapEvent slots[capacity]{};
	std::atomic<GapCount> read{0}, write{0};
};

// Zero-based stream cursors, not graph or recording offsets. The source's
// own position is exact; other cursors are independent progress samples.
// Observed counts structurally valid input blocks, including flagged or
// unqueued frames. Render includes zero fill. Neither resets on reconnect.
struct GapTrace {
	GapQueue capture, render, control;
	std::atomic<GapCount> observed{0}, enqueued{0}, rendered{0};

	void note(GapQueue &q, const char *kind, GapCount frames = 0) noexcept
	{
		q.push({kind, gap_now_ns(), observed.load(std::memory_order_relaxed),
			enqueued.load(std::memory_order_relaxed), rendered.load(std::memory_order_relaxed),
			frames});
	}

	void finish_capture(GapCount frames, GapCount wrote, bool connected) noexcept
	{
		enqueued.fetch_add(wrote, std::memory_order_relaxed);
		observed.fetch_add(wrote, std::memory_order_relaxed);
		if (wrote < frames) {
			note(capture, connected ? "discard_before" : "no_render", frames - wrote);
			observed.fetch_add(frames - wrote, std::memory_order_relaxed);
		}
	}

	void finish_render(GapCount frames, GapCount got) noexcept
	{
		rendered.fetch_add(got, std::memory_order_relaxed);
		if (got < frames) {
			note(render, "underrun", frames - got);
			rendered.fetch_add(frames - got, std::memory_order_relaxed);
		}
	}
};

// CLI owns trace from before startup until after fxpw_stop joins producers.
FXPW *start_with_trace(const char *sink_name, const wchar_t *preset_path,
			const char *out_name, int make_default, int bypass, int stats,
			int quiet, char *err, size_t errsz, fxpw_cancel_fn cancel,
			void *ctx, GapTrace *trace);
} // namespace saucefx
