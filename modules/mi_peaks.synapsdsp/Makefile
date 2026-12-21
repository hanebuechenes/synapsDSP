CXX ?= g++
ROOT := /home/cyrano/data/cloud.local.lan/3CODE/apps/synapsDSP
MI_ROOT := $(ROOT)/third_party/mutable_instruments
TARGET := bin/linux_x86_64/libmi_peaks.synapsdsp.so

CXXFLAGS ?= -O2 -fPIC -std=c++17 -Wall -Wextra -fno-exceptions -Wno-unused-parameter -DTEST
INCLUDES := -I$(ROOT)/modules/mi_peaks.synapsdsp/compat -I$(ROOT)/include -I$(MI_ROOT) -I$(MI_ROOT)/stmlib -I$(MI_ROOT)/peaks

PEAKS_SRCS := \
  $(MI_ROOT)/peaks/drums/bass_drum.cc \
  $(MI_ROOT)/peaks/drums/fm_drum.cc \
  $(MI_ROOT)/peaks/drums/high_hat.cc \
  $(MI_ROOT)/peaks/drums/snare_drum.cc \
  $(MI_ROOT)/peaks/modulations/lfo.cc \
  $(MI_ROOT)/peaks/modulations/multistage_envelope.cc \
  $(MI_ROOT)/peaks/processors.cc \
  $(MI_ROOT)/peaks/resources.cc \
  $(MI_ROOT)/stmlib/utils/random.cc

BUILD_DIR := build
OBJS := $(patsubst $(ROOT)/%,$(BUILD_DIR)/%,$(PEAKS_SRCS:.cc=.o)) $(BUILD_DIR)/wrapper.o

all: $(TARGET)

$(BUILD_DIR)/%.o: $(ROOT)/%.cc
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(INCLUDES) -c $< -o $@

$(BUILD_DIR)/wrapper.o: src/wrapper.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(INCLUDES) -c $< -o $@

$(TARGET): $(OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -shared $(OBJS) -lm -o $@

clean:
	rm -rf $(BUILD_DIR) $(TARGET)

.PHONY: all clean
