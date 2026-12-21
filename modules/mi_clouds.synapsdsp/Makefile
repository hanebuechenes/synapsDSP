CXX ?= g++
ROOT := /home/cyrano/data/cloud.local.lan/3CODE/apps/synapsDSP
MI_ROOT := $(ROOT)/third_party/mutable_instruments
TARGET := bin/linux_x86_64/libmi_clouds.synapsdsp.so

CXXFLAGS ?= -O2 -fPIC -std=c++17 -Wall -Wextra -fno-exceptions -Wno-unused-parameter -DTEST
INCLUDES := -I$(ROOT)/modules/mi_clouds.synapsdsp/compat -I$(ROOT)/include -I$(MI_ROOT) -I$(MI_ROOT)/stmlib -I$(MI_ROOT)/clouds

CLOUDS_SRCS := \
  $(MI_ROOT)/clouds/dsp/correlator.cc \
  $(MI_ROOT)/clouds/dsp/granular_processor.cc \
  $(MI_ROOT)/clouds/dsp/mu_law.cc \
  $(MI_ROOT)/clouds/dsp/pvoc/frame_transformation.cc \
  $(MI_ROOT)/clouds/dsp/pvoc/phase_vocoder.cc \
  $(MI_ROOT)/clouds/dsp/pvoc/stft.cc \
  $(MI_ROOT)/clouds/resources.cc \
  $(MI_ROOT)/stmlib/dsp/atan.cc \
  $(MI_ROOT)/stmlib/dsp/units.cc \
  $(MI_ROOT)/stmlib/utils/random.cc

BUILD_DIR := build
OBJS := $(patsubst $(ROOT)/%,$(BUILD_DIR)/%,$(CLOUDS_SRCS:.cc=.o)) $(BUILD_DIR)/wrapper.o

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
