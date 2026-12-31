// Offline: no PipeWire, device or worker required.
#include "gap_events.h"
#include <cassert>
#include <cstdio>

int main()
{
	using namespace saucefx;
	GapTrace trace;
	GapEvent e{};
	assert(!trace.capture.pop(e));
	trace.note(trace.capture, "invalid_empty", 128);
	trace.finish_capture(128, 64, true);
	trace.finish_capture(256, 0, false);
	trace.finish_render(128, 96);
	trace.finish_render(64, 0);
	const auto before_drain = gap_now_ns();

	assert(trace.capture.pop(e) && e.observed == 0 && e.frames == 128);
	assert(trace.capture.pop(e) && e.observed == 64 && e.enqueued == 64 && e.frames == 64);
	assert(trace.capture.pop(e) && e.observed == 128 && e.enqueued == 64 && e.frames == 256);
	assert(!trace.capture.pop(e));
	assert(trace.render.pop(e) && e.rendered == 96 && e.frames == 32);
	assert(e.observed == 384 && e.enqueued == 64 && e.ns > 0 && e.ns <= before_drain);
	const auto first = e.ns;
	assert(trace.render.pop(e) && e.rendered == 128 && e.frames == 64);
	assert(e.ns >= first && e.ns <= before_drain && !trace.render.pop(e));

	// Full queue must not overwrite earlier evidence or block another source.
	for (unsigned i = 0; i < GapQueue::capacity + 3; ++i)
		trace.note(trace.render, "trim", i);
	trace.note(trace.control, "flush", 11);
	assert(trace.control.pop(e) && e.frames == 11 && e.rendered == 192);
	assert(trace.render.lost == 3 && trace.control.lost == 0);
	for (unsigned i = 0; i < GapQueue::capacity; ++i)
		assert(trace.render.pop(e) && e.frames == i);
	assert(!trace.render.pop(e));
	trace.finish_render(32, 2);
	assert(trace.render.pop(e) && e.rendered == 194 && e.frames == 30);
	puts("gap events: burst positions, timestamps, overflow and reuse passed");
}
