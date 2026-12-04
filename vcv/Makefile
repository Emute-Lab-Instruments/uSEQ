# VCV Rack plugin for uSEQ.
# Build:      make            (RACK_DIR defaults to ~/src/rack-sdk/Rack-SDK)
# Install:    make install    (copies into the Rack user plugins folder)
# Host test:  make host-test  (engine + host, no Rack; runs build/host_test)
RACK_DIR ?= $(HOME)/src/rack-sdk/Rack-SDK

SOURCES += $(wildcard src/*.cpp)

DISTRIBUTABLES += res
DISTRIBUTABLES += $(wildcard LICENSE*)

# ── uSEQ engine, compiled from the firmware tree ──────────────────────────
# Desktop capacity profile (not USEQ_FIRMWARE_PROFILE): VCV has the memory
# for the larger node/source limits that 16 outputs want.
ENGINE_DIR := ../uSEQ/src
ENGINE_SOURCES := \
	utils/string.cpp utils/common.cpp utils/itoa.cpp utils/log.cpp \
	devtools/devtools.cpp \
	signal_engine/diagnostics.cpp signal_engine/token.cpp \
	signal_engine/cell_store.cpp signal_engine/node_pool.cpp \
	signal_engine/executor.cpp signal_engine/graph_builder.cpp \
	signal_engine/compiler_pipeline.cpp signal_engine/cold_eval.cpp \
	signal_engine/state_registry.cpp signal_engine/synth_registry.cpp \
	signal_engine/synth_graph.cpp signal_engine/program_semantics.cpp \
	signal_engine/temporal_query.cpp \
	firmware/serial_protocol.cpp firmware/serial_protocol_dispatch.cpp \
	firmware/serial_protocol_encoding.cpp firmware/serial_protocol_handlers.cpp
ENGINE_OBJECTS := $(patsubst %.cpp, build/engine/%.cpp.o, $(ENGINE_SOURCES))
OBJECTS += $(ENGINE_OBJECTS)

ENGINE_DEFINES := -DUSE_STD_IO -DNO_ETL -DUSE_OWN_ARDUINO_STR \
	-DENABLE_SIGNAL_ENGINE -DUSEQ_EXTENDED_INPUTS -DUSEQ_VCV_RACK

FLAGS += -I$(ENGINE_DIR) $(ENGINE_DEFINES)
# Rack's compile.mk sets -std=c++11; the engine needs C++17.
EXTRA_CXXFLAGS += -std=c++17

include $(RACK_DIR)/arch.mk
ifdef ARCH_WIN
	LDFLAGS += -lws2_32
endif

include $(RACK_DIR)/plugin.mk

# The native meson build force-includes pch.h, so engine sources may rely
# on it for standard headers.
build/engine/%.cpp.o: $(ENGINE_DIR)/%.cpp
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -include $(ENGINE_DIR)/pch.h -c -o $@ $<

-include $(ENGINE_OBJECTS:.o=.d)

# ── Host test (no Rack) ───────────────────────────────────────────────────
build/host_test: test/host_test.cpp build/src/UseqHost.cpp.o $(ENGINE_OBJECTS)
	@mkdir -p $(@D)
	$(CXX) -std=c++17 -O2 -Wall -Wextra -Isrc -I$(ENGINE_DIR) $(ENGINE_DEFINES) \
		-o $@ $^ -lpthread

host-test: build/host_test
	./build/host_test

.PHONY: host-test
