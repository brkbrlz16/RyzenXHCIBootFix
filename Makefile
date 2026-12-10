# Builds RyzenXHCIBootFix.kext with the command-line tools (no Xcode project).
# Needs acidanthera/MacKernelSDK checked out next to this file:
#   git clone --depth 1 https://github.com/acidanthera/MacKernelSDK.git

NAME    := RyzenXHCIBootFix
SDK     ?= MacKernelSDK
SRC     := RyzenXHCIBootFix
BUILD   := build
KEXT    := $(BUILD)/$(NAME).kext
TARGET  := -target x86_64-apple-macos10.15

CC      := xcrun clang
CXX     := xcrun clang++

COMMON  := $(TARGET) -mkernel -nostdinc -fno-builtin -fno-common \
           -fno-stack-protector -O2 -Wall \
           -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT \
           -I$(SDK)/Headers

CFLAGS   := $(COMMON) -std=c11
CXXFLAGS := $(COMMON) -std=c++17 -fapple-kext -fno-rtti -fno-exceptions -fno-use-cxa-atexit \
            -mllvm -disable-atexit-based-global-dtor-lowering \
            -Wno-inconsistent-missing-override

LDFLAGS := $(TARGET) -nostdlib -Xlinker -kext

OBJS := $(BUILD)/$(NAME).o
INFO := $(BUILD)/kmod_info.o

.PHONY: all clean

all: $(KEXT)

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/$(NAME).o: $(SRC)/$(NAME).cpp $(SRC)/$(NAME).hpp | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(INFO): $(SRC)/kmod_info.c | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

# Link order required by libkmod: objects, libkmodc++, kmod_info, libkmod
$(BUILD)/$(NAME): $(OBJS) $(INFO)
	$(CXX) $(LDFLAGS) $(OBJS) $(SDK)/Library/universal/libkmodc++.a $(INFO) \
	    $(SDK)/Library/x86_64/libkmod.a -o $@

$(KEXT): $(BUILD)/$(NAME) $(SRC)/Info.plist
	rm -rf $(KEXT)
	mkdir -p $(KEXT)/Contents/MacOS
	cp $(BUILD)/$(NAME) $(KEXT)/Contents/MacOS/$(NAME)
	cp $(SRC)/Info.plist $(KEXT)/Contents/Info.plist

clean:
	rm -rf $(BUILD)
