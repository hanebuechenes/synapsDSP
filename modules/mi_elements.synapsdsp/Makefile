CXX ?= g++
CXXFLAGS ?= -O2 -fPIC -std=c++17 -Wall -Wextra -fno-exceptions -Wno-unused-parameter -DTEST -include $(ROOT)/modules/mi_elements.synapsdsp/compat/stmlib_x86_shim.h
LDFLAGS ?= -shared

ROOT := /home/cyrano/data/cloud.local.lan/3CODE/apps/synapsDSP
MI := $(ROOT)/third_party/mutable_instruments
INCLUDES := -I$(ROOT)/modules/mi_elements.synapsdsp/compat -I$(ROOT)/include -I$(MI) -I$(MI)/stmlib -I$(MI)/elements

SRCS_MI := \
	$(MI)/elements/dsp/part.cc \
	$(MI)/elements/dsp/voice.cc \
	$(MI)/elements/dsp/resonator.cc \
	$(MI)/elements/dsp/string.cc \
	$(MI)/elements/dsp/tube.cc \
	$(MI)/elements/dsp/exciter.cc \
	$(MI)/elements/dsp/multistage_envelope.cc \
	$(MI)/elements/dsp/ominous_voice.cc \
	$(MI)/elements/resources.cc \
	$(MI)/stmlib/dsp/atan.cc \
	$(MI)/stmlib/dsp/units.cc \
	$(MI)/stmlib/utils/random.cc

SRCS_WRAP := src/wrapper.cpp
OBJS := $(patsubst %.cc,build/%.o,$(SRCS_MI)) build/wrapper.o
TARGET := bin/linux_x86_64/libmi_elements.synapsdsp.so

all: $(TARGET)

build/%.o: %.cc
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(INCLUDES) -c $< -o $@

build/wrapper.o: $(SRCS_WRAP)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(INCLUDES) -c $< -o $@

$(TARGET): $(OBJS)
	@mkdir -p $(dir $@)
	$(CXX) $(LDFLAGS) $^ -lm -o $@

clean:
	rm -rf build $(TARGET)
