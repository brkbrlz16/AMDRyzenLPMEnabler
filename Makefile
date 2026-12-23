# AMDRyzenLPMEnabler: builds the kext with clang and MacKernelSDK (no Xcode project).
#
#   make            -> build/Release/AMDRyzenLPMEnabler.kext
#   make zip        -> build/AMDRyzenLPMEnabler-<version>-RELEASE.zip
#   make DEBUG=1    -> -O0 -g build
#
# MacKernelSDK: git clone https://github.com/acidanthera/MacKernelSDK

VERSION   ?= $(shell cat VERSION)
NAME      := AMDRyzenLPMEnabler
SDK       ?= MacKernelSDK
BUILD     := build/Release
KEXT      := $(BUILD)/$(NAME).kext
OBJDIR    := build/obj

CC        := xcrun clang
CXX       := xcrun clang++
MINOS     := -mmacosx-version-min=10.15
ARCH      := -arch x86_64

ifeq ($(DEBUG),1)
OPT := -O0 -g
else
OPT := -O2
endif

COMMON := $(ARCH) $(MINOS) $(OPT) -mkernel -nostdinc -nostdlib -fno-builtin -fno-common \
          -DKERNEL -DMODULE_VERSION='"$(VERSION)"' -I$(SDK)/Headers \
          -Wall -Wno-unused-parameter
CFLAGS   := $(COMMON) -std=gnu11
CXXFLAGS := $(COMMON) -std=gnu++17 -fapple-kext -fno-rtti -fno-exceptions -fno-use-cxa-atexit \
            -Wno-inconsistent-missing-override

# -mkernel links no compiler runtime on its own; Xcode adds cc_kext explicitly.
CC_KEXT  := $(wildcard $(shell xcrun clang -print-resource-dir 2>/dev/null)/lib/darwin/libclang_rt.cc_kext.a)

LDFLAGS  := $(ARCH) $(MINOS) -nostdlib -Xlinker -kext -Xlinker -export_dynamic \
            -L$(SDK)/Library/x86_64 -lkmod $(CC_KEXT)

OBJS := $(OBJDIR)/AMDRyzenLPMEnabler.o $(OBJDIR)/kmod_info.o

all: $(KEXT)

$(OBJDIR)/%.o: $(NAME)/%.cpp $(NAME)/$(NAME).hpp | $(OBJDIR)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OBJDIR)/%.o: $(NAME)/%.c | $(OBJDIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJDIR):
	mkdir -p $@

$(KEXT): $(OBJS) $(NAME)/Info.plist
	rm -rf $@
	mkdir -p $@/Contents/MacOS
	$(CXX) $(OBJS) $(LDFLAGS) -o $@/Contents/MacOS/$(NAME)
	sed 's/__VERSION__/$(VERSION)/g' $(NAME)/Info.plist > $@/Contents/Info.plist
	plutil -lint $@/Contents/Info.plist

# The release zip carries the licenses its contents ask for.
zip: $(KEXT)
	rm -rf build/zip build/$(NAME)-$(VERSION)-RELEASE.zip
	mkdir -p build/zip/licenses
	cp -R $(KEXT) build/zip/
	cp LICENSE CREDITS.md build/zip/
	cp $(SDK)/LICENSE.txt build/zip/licenses/MacKernelSDK-LICENSE.txt
	cd build/zip && zip -qry ../$(NAME)-$(VERSION)-RELEASE.zip .

clean:
	rm -rf build

.PHONY: all zip clean
