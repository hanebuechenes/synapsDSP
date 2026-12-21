CXX ?= g++
ROOT := /home/cyrano/data/cloud.local.lan/3CODE/apps/synapsDSP
MI_ROOT := $(ROOT)/third_party/mutable_instruments
TARGET := bin/linux_x86_64/libmi_grids.synapsdsp.so

CXXFLAGS ?= -O2 -fPIC -std=c++17 -Wall -Wextra -fno-exceptions -Wno-unused-parameter -DTEST
AVRLIB_INC := $(if $(wildcard $(MI_ROOT)/avrlib),-I$(MI_ROOT)/avrlib,-I$(ROOT)/modules/mi_grids.synapsdsp/compat)
INCLUDES := $(AVRLIB_INC) -I$(ROOT)/include -I$(MI_ROOT) -I$(MI_ROOT)/stmlib -I$(MI_ROOT)/grids

GRIDS_SRCS := \
  $(MI_ROOT)/grids/pattern_generator.cc \
  $(MI_ROOT)/grids/resources.cc

BUILD_DIR := build
OBJS := $(patsubst $(ROOT)/%,$(BUILD_DIR)/%,$(GRIDS_SRCS:.cc=.o)) $(BUILD_DIR)/wrapper.o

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
