# NES Emulator for RetroDE
# Build natively on HPS:  make
# Cross-compile:          make CROSS=aarch64-linux-gnu-

CROSS    ?=
CXX      = $(CROSS)g++
CXXFLAGS = -O2 -fno-strict-aliasing -I. -Iinfones -Wno-write-strings -Wno-narrowing
LDFLAGS  = -static -lm
TARGET   = nes_emulator

SRCS = InfoNES_System_RetroDE.cpp \
       infones/InfoNES.cpp \
       infones/InfoNES_Mapper.cpp \
       infones/InfoNES_pAPU.cpp \
       infones/K6502.cpp

$(TARGET): $(SRCS)
	$(CXX) $(CXXFLAGS) -o $@ $^ $(LDFLAGS)

clean:
	rm -f $(TARGET)

.PHONY: clean
