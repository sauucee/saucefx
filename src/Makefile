# SauceFX - Linux sound EQ and audio enhancement app: DfxDsp static library + WAV harness
#
# Builds the 94-file DSP source list in src/sources.txt on Fedora with GCC,
# plus the shared helper modules (audiopassthru/src/pstr,MTH,FILE,SLOUT)
# that the DSP links against, plus SauceFX's POSIX shims (src/shims/*.cpp,
# replacing the Win32-only reg layer).
# Run from anywhere: make -C src
# Run the harness:   make -C src run IN=audio.wav [PRESET="Jazz"]

ROOT       := ..
DSP        := $(ROOT)/dsp
SRC_DIR    := .
BUILD      := build
OBJDIR     := $(BUILD)/obj
BIN        := $(BUILD)/bin
LIB        := $(BUILD)/libdfxdsp_linux.a
HARNESS    := $(BIN)/fxdspharness
PWBRIDGE_LIB := $(BUILD)/libfxpw.a
PW_OBJS    := $(BUILD)/pwbridge/fxpw.o $(BUILD)/pwbridge/outputs.o
PW_ARCHIVES := $(PWBRIDGE_LIB) $(LIB)
EQ_REGISTRY_TEST := $(BIN)/eqregistrytest
DSP_SIGNAL_TEST := $(BIN)/dspsignaltest
VALS_READ_TEST := $(BIN)/valsreadtest
MISC_TEST := $(BIN)/misctest
EQ_RACE_ITERS ?= 250

CC  := gcc
CXX := g++
AR  := ar

# Same preprocessor state as the original DfxDsp build (software-DSP target),
# plus Linux. WIN32 is deliberately NOT defined (see docs/ENGINEERING.md).
DEFINES := -DDSPSOFT_TARGET -DPT_DSP_BUILD=PT_DSP_DFX -DPT_NON_MFC -DNDEBUG

# -funsigned-char deliberately DIVERGES from MSVC (whose char is signed by
# default): it is the configuration every Linux waveform and registry test
# has been validated against. -fno-strict-aliasing: legacy C DSP code
# predates strict-aliasing rules.
COMMON   := -O2 -funsigned-char -fno-strict-aliasing -w
# Strict c99 hides the POSIX declarations (nanosleep, struct timespec) the
# shims and dsp helpers use; _DEFAULT_SOURCE restores glibc's default
# visibility (C++ builds get it from g++'s implicit _GNU_SOURCE).
CFLAGS   := $(COMMON) -std=c99 -D_DEFAULT_SOURCE
CXXFLAGS := $(COMMON) -std=c++17
# Name the dependency file and target explicitly for both -c and one-step
# compile/link recipes. -MP lets a source stop including a deleted header.
DEPFLAGS = -MMD -MP -MF $(basename $@).d -MT $@

# Include order mirrors the MSVC project + the SauceFX shim dir first so the
# stubs (windows.h, mmsystem.h, ...) win.
INCLUDES := -I$(SRC_DIR)/include \
            -I$(DSP)/include \
            -I$(DSP)/ptutil/include \
            -I$(DSP)/ptutil/dfxp \
            -I$(DSP)/ptutil \
            -I$(DSP)/ptutil/PWAV \
            -I$(DSP)/../audiopassthru/include

# Source list: repo-root-relative paths in src/sources.txt.
SRCS := $(shell cat $(SRC_DIR)/sources.txt)
OBJS := $(patsubst %,$(OBJDIR)/%,$(patsubst %.cpp,%.o,$(patsubst %.c,%.o,$(SRCS))))

.PHONY: all run test test-eq-registry test-dsp-signals test-vals-read test-misc test-audio-latency test-silence-gate test-pwbridge test-output-routing rt clean

# make -C src must produce both archives the Rust host links
# (crates/saucefx-host/build.rs); the bridge half needs
# pipewire-devel and pulseaudio-libs-devel (see below).
all: $(HARNESS) $(PWBRIDGE_LIB)

$(OBJDIR)/%.o: $(ROOT)/%.c | $(OBJDIR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(DEFINES) $(INCLUDES) -c -o $@ $<

$(OBJDIR)/%.o: $(ROOT)/%.cpp | $(OBJDIR)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(DEPFLAGS) $(DEFINES) $(INCLUDES) -c -o $@ $<

# Build fresh archives so a source removed from the list cannot leave an
# old member behind. Only object files belong in the archive.
$(LIB): $(OBJS) $(SRC_DIR)/sources.txt
$(PWBRIDGE_LIB): $(PW_OBJS)
$(LIB) $(PWBRIDGE_LIB): Makefile
	@mkdir -p $(dir $@)
	@rm -f $@.tmp
	$(AR) rcs $@.tmp $(filter %.o,$^)
	@mv -f $@.tmp $@

$(HARNESS): $(SRC_DIR)/harness/fxdspharness.cpp $(LIB) | $(BIN)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(DEPFLAGS) -I$(DSP)/include -I$(DSP) -I$(SRC_DIR)/include \
		-o $@ $(SRC_DIR)/harness/fxdspharness.cpp $(LIB) -lm

run: $(HARNESS)
	$(HARNESS) $(IN) $(OUT) $(PRESET)

$(EQ_REGISTRY_TEST): $(SRC_DIR)/harness/eqregistrytest.cpp $(LIB) | $(BIN)
	$(CXX) $(CXXFLAGS) $(DEPFLAGS) -I$(DSP)/include -I$(DSP) -I$(DSP)/ptutil/include -I$(SRC_DIR)/include -I$(SRC_DIR)/shims \
		-o $@ $< $(LIB) -pthread -lm

test-eq-registry: $(EQ_REGISTRY_TEST)
	$(EQ_REGISTRY_TEST) $(EQ_RACE_ITERS)

$(DSP_SIGNAL_TEST): $(SRC_DIR)/harness/dspsignaltest.cpp $(LIB) | $(BIN)
	$(CXX) $(CXXFLAGS) $(DEPFLAGS) -I$(DSP)/include -I$(DSP) -I$(DSP)/ptutil/include -I$(SRC_DIR)/include -I$(SRC_DIR)/shims \
		-o $@ $< $(LIB) -pthread -lm

test-dsp-signals: $(DSP_SIGNAL_TEST)
	$(DSP_SIGNAL_TEST)

# valsRead() .fac reader hardening (issue #50): truncated/malformed files.
$(VALS_READ_TEST): $(SRC_DIR)/harness/valsreadtest.cpp $(LIB) | $(BIN)
	$(CXX) $(CXXFLAGS) $(DEPFLAGS) -I$(DSP)/include -I$(DSP) -I$(DSP)/ptutil/include -I$(SRC_DIR)/include \
		-o $@ $< $(LIB) -lm

test-vals-read: $(VALS_READ_TEST)
	$(VALS_READ_TEST)

# Linux POSIX shim behavioural tests (src/shims/misc_linux.cpp): link
# against the shim object (compiled separately) to avoid the st_mtime
# macro collision when the shim is #included.
$(OBJDIR)/src/shims/misc_linux.o: $(SRC_DIR)/shims/misc_linux.cpp | $(OBJDIR)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(DEPFLAGS) $(DEFINES) $(INCLUDES) -c -o $@ $<

# $(BINARIES) also depend on Makefile (recipe tracking, line above); filter it
# out of the link inputs or $^ passes it to the linker as an object file.
$(MISC_TEST): $(SRC_DIR)/harness/misctest.cpp $(OBJDIR)/src/shims/misc_linux.o | $(BIN)
	$(CXX) $(CXXFLAGS) $(DEPFLAGS) $(DEFINES) $(INCLUDES) -o $@ $(filter-out Makefile,$^) -lm

test-misc: $(MISC_TEST)
	$(MISC_TEST)

# Sink lifecycle regressions: restart reaping (SIGKILL + relaunch) and
# live-sibling preservation. Needs pactl, plus unprivileged user/PID
# namespaces for the restart test; scripts exit 77 when unavailable.
test: test-eq-registry test-dsp-signals test-vals-read test-misc test-audio-latency test-silence-gate test-pwbridge $(BIN)/silencefloor rt test-output-routing
	@bash $(SRC_DIR)/harness/sinkrestarttest.sh "$(abspath $(RT))"; \
		rc=$$?; [ $$rc -eq 0 ] || [ $$rc -eq 77 ]
	@bash $(SRC_DIR)/harness/sinklivesiblingtest.sh "$(abspath $(RT))"; \
		rc=$$?; [ $$rc -eq 0 ] || [ $$rc -eq 77 ]

# PipeWire bridge (library form + CLI). Needs
# pipewire-devel and pulseaudio-libs-devel installed.
PW_CFLAGS := $(shell pkg-config --cflags libpipewire-0.3 libpulse 2>/dev/null)
PW_LIBS   := $(shell pkg-config --libs libpipewire-0.3 libpulse 2>/dev/null)
RT        := $(BIN)/saucefxrt
PWDIR     := $(SRC_DIR)/pwbridge
OUTPUT_ROUTING_TEST := $(BIN)/outputroutingtest
AUDIO_LATENCY_TEST := $(BIN)/audiolatencytest
PW_DFLAGS := -I$(PWDIR) -I$(DSP)/include -I$(DSP)/ptutil/include -I$(DSP) -I$(SRC_DIR)/include

rt: $(RT)

$(BUILD)/pwbridge/%.o: $(PWDIR)/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(DEPFLAGS) $(DEFINES) $(PW_DFLAGS) $(PW_CFLAGS) \
		-c -o $@ $<

$(RT): $(PWDIR)/saucefxrt.cpp $(PW_ARCHIVES) | $(BIN)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(DEPFLAGS) $(PW_DFLAGS) $(PW_CFLAGS) -o $@ $< \
		$(PW_ARCHIVES) $(PW_LIBS) -lpthread -lm

$(OUTPUT_ROUTING_TEST): $(SRC_DIR)/harness/outputroutingtest.cpp $(PW_ARCHIVES) | $(BIN)
	$(CXX) $(CXXFLAGS) $(DEPFLAGS) $(PW_DFLAGS) $(PW_CFLAGS) \
		-Wl,--wrap=pw_stream_connect,--wrap=pa_context_connect,--wrap=pa_context_get_server_info -o $@ $< \
		$(PW_ARCHIVES) $(PW_LIBS) -lpthread -lm

test-output-routing: $(OUTPUT_ROUTING_TEST) $(RT)
	@bash $(SRC_DIR)/harness/outputroutingtest.sh "$(abspath $(OUTPUT_ROUTING_TEST))"; \
		rc=$$?; [ $$rc -eq 0 ] || [ $$rc -eq 77 ]

$(BIN)/silencefloor: $(SRC_DIR)/harness/silencefloor.cpp $(PW_ARCHIVES) | $(BIN)
	$(CXX) $(CXXFLAGS) $(DEPFLAGS) $(DEFINES) $(PW_DFLAGS) $(PW_CFLAGS) -o $@ $< \
		$(PW_ARCHIVES) $(PW_LIBS) -lpthread -lm

$(AUDIO_LATENCY_TEST): $(SRC_DIR)/harness/audiolatencytest.cpp $(PW_ARCHIVES) | $(BIN)
	$(CXX) $(CXXFLAGS) $(DEPFLAGS) $(DEFINES) $(PW_DFLAGS) $(PW_CFLAGS) \
		-Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=free -o $@ $< \
		$(PW_ARCHIVES) $(PW_LIBS) -lpthread -lm

test-audio-latency: $(AUDIO_LATENCY_TEST)
	$(AUDIO_LATENCY_TEST)

# The digital-silence gate is header-only in the bridge; its regression
# test builds standalone and is wired into `make test` via test-silence-gate.
SILENCE_GATE_TEST := $(BIN)/silencegatetest

$(SILENCE_GATE_TEST): $(SRC_DIR)/harness/silencegatetest.cpp | $(BIN)
	$(CXX) $(CXXFLAGS) $(DEPFLAGS) -I$(PWDIR) -o $@ $< -lm

test-silence-gate: $(SILENCE_GATE_TEST)
	$(SILENCE_GATE_TEST)

# Headless pwbridge behavioural tests (ring buffer, sink-tag parsing,
# output selection, worker pacing, NULL-handle entry points). The test
# includes fxpw.cpp directly, so link only outputs.o + the DSP archive;
# linking PWBRIDGE_LIB would duplicate the fxpw symbols.
$(BIN)/pwbridgetest: $(SRC_DIR)/harness/pwbridgetest.cpp $(BUILD)/pwbridge/outputs.o $(LIB) | $(BIN)
	$(CXX) $(CXXFLAGS) $(DEPFLAGS) $(DEFINES) $(PW_DFLAGS) $(PW_CFLAGS) -o $@ $< \
		$(BUILD)/pwbridge/outputs.o $(LIB) $(PW_LIBS) -lpthread -lm

$(BIN)/gapeventtest: $(SRC_DIR)/harness/gapeventtest.cpp | $(BIN)
	$(CXX) $(CXXFLAGS) $(DEPFLAGS) -I$(PWDIR) -o $@ $<

test-pwbridge: $(BIN)/pwbridgetest $(BIN)/gapeventtest
	$(BIN)/pwbridgetest
	$(BIN)/gapeventtest

# Track recipe changes and only load dependencies of current build targets.
# The CLI and each harness compile directly into a binary, with no .o step.
BINARIES := $(HARNESS) $(EQ_REGISTRY_TEST) $(DSP_SIGNAL_TEST) $(VALS_READ_TEST) $(MISC_TEST) \
            $(RT) $(OUTPUT_ROUTING_TEST) $(BIN)/silencefloor $(AUDIO_LATENCY_TEST) $(SILENCE_GATE_TEST) $(BIN)/pwbridgetest $(BIN)/gapeventtest
$(OBJS) $(PW_OBJS) $(BINARIES): Makefile
DEPS := $(OBJS:.o=.d) $(PW_OBJS:.o=.d) $(addsuffix .d,$(BINARIES))
-include $(DEPS)

clean:
	rm -rf $(BUILD)

$(OBJDIR) $(BIN):
	mkdir -p $@
