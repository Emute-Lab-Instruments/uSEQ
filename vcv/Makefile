# VCV Rack plugin for uSEQ.
# Build:   make            (RACK_DIR defaults to ~/src/rack-sdk/Rack-SDK)
# Install: make install    (copies into the Rack user plugins folder)
RACK_DIR ?= $(HOME)/src/rack-sdk/Rack-SDK

SOURCES += $(wildcard src/*.cpp)

DISTRIBUTABLES += res
DISTRIBUTABLES += $(wildcard LICENSE*)

include $(RACK_DIR)/arch.mk
ifdef ARCH_WIN
	LDFLAGS += -lws2_32
endif

include $(RACK_DIR)/plugin.mk
