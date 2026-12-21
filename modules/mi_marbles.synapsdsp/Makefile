CXX ?= g++
ROOT := /home/cyrano/data/cloud.local.lan/3CODE/apps/synapsDSP
MI_ROOT := $(ROOT)/third_party/mutable_instruments
TARGET := bin/linux_x86_64/libmi_marbles.synapsdsp.so

CXXFLAGS ?= -O2 -fPIC -std=c++17 -Wall -Wextra -fno-exceptions -Wno-unused-parameter -DTEST
INCLUDES := -I$(ROOT)/include -I$(MI_ROOT) -I$(MI_ROOT)/stmlib -I$(MI_ROOT)/marbles

MARBLES_SRCS := \
  $(MI_ROOT)/marbles/ramp/ramp_extractor.cc \
  $(MI_ROOT)/marbles/resources.cc \
  $(MI_ROOT)/marbles/random/discrete_distribution_quantizer.cc \
  $(MI_ROOT)/marbles/random/lag_processor.cc \
  $(MI_ROOT)/marbles/random/output_channel.cc \
  $(MI_ROOT)/marbles/random/quantizer.cc \
  $(MI_ROOT)/marbles/random/t_generator.cc \
  $(MI_ROOT)/marbles/random/x_y_generator.cc \
  $(MI_ROOT)/stmlib/dsp/atan.cc \
  $(MI_ROOT)/stmlib/dsp/units.cc \
  $(MI_ROOT)/stmlib/utils/random.cc

BUILD_DIR := build
OBJS := $(patsubst $(ROOT)/%,$(BUILD_DIR)/%,$(MARBLES_SRCS:.cc=.o)) $(BUILD_DIR)/wrapper.o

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
