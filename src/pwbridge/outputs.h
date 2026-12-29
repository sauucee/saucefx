/* Live output/port discovery through PipeWire's PulseAudio compatibility server.
 * Audio processing still uses native PipeWire streams. */
#ifndef SAUCEFX_OUTPUTS_H
#define SAUCEFX_OUTPUTS_H

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace saucefx {

struct OutputPort {
	std::string name;
	std::string description;
	bool available = true; /* unknown jack availability is usable */
	uint32_t priority = 0;
	bool operator==(const OutputPort &other) const;
};

struct OutputDevice {
	std::string name;
	std::string description;
	std::string activePort;
	std::vector<OutputPort> ports;
	int priority = 0;
	bool external = false;
	bool available(std::string_view port = {}) const;
	bool hasAvailablePort(std::string_view port) const;
	bool operator==(const OutputDevice &other) const;
};

struct OutputSnapshot {
	std::vector<OutputDevice> devices;
	std::string defaultSink;
	std::string automaticSink; /* last physical default, never SauceFX */
	bool connected = false;
	bool virtualSinkPresent = false;
	unsigned pendingDefaults = 0;
};

struct SinkModule {
	uint32_t index;
	uint64_t generation;
	std::string arguments;
};

/* Borrowed only by synchronous startup calls. A cancellation is final even
 * if its caller uses a one-shot callback. Never retain it for reconnects. */
struct StartupCancellation {
	int (*poll)(void *);
	void *context;
	bool cancelled = false;
	bool requested()
	{
		if (!cancelled && poll)
			cancelled = poll(context) != 0;
		return cancelled;
	}
};

bool isFallbackSink(const std::string &name);

/* A missing preferred device/port temporarily falls back. Keeping the preference
 * separate from the active target lets a Bluetooth/USB device reconnect. */
const OutputDevice *chooseOutput(const OutputSnapshot &snapshot,
				std::string_view preferred,
				std::string_view port = {});

class OutputMonitor {
public:
	// Called under the snapshot lock. Only signal a waiting consumer here.
	explicit OutputMonitor(const std::string &virtualSink, std::function<void()> changed = {});
	~OutputMonitor();
	bool start(std::string &error, StartupCancellation *cancel = nullptr);
	/* Stable until the last reader releases it. Idle polls reuse the
	 * same device list, including all descriptions and jack ports. */
	std::shared_ptr<const OutputSnapshot> snapshot() const;
	/* Use the same bounded Pulse connection for virtual sink management.
	 * An index from a previous server must never be used after reconnect. */
	bool listNullSinks(std::vector<SinkModule> &modules, StartupCancellation *cancel = nullptr);
	bool loadNullSink(const std::string &arguments, StartupCancellation *cancel = nullptr);
	bool unloadNullSink(const SinkModule &module, StartupCancellation *cancel = nullptr);
	bool setDefault(const std::string &name, StartupCancellation *cancel = nullptr);
	/* During shutdown, preserve any newer default selected outside the app. */
	bool restoreDefault(const std::string &name);
	/* Never wait for a server reply on the GUI or PipeWire control loop.
	 * True means submitted. The next snapshot confirms the change.
	 * A worker retry may refresh a stale connection instead of writing. */
	bool requestDefault(const std::string &name, bool retry = false);
	bool requestPort(const std::string &name, const std::string &port);
	/* Interrupt any reconnect operation and share one teardown deadline. */
	void beginShutdown();

private:
	struct Impl;
	std::unique_ptr<Impl> impl;
};

} // namespace saucefx
#endif
