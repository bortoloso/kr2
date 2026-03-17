# GNU Makefile for KR2 – MSYS2 UCRT64 (MinGW-w64)
# Build: mingw32-make
# Clean: mingw32-make clean

CC       ?= gcc
CFLAGS   ?= -O2 -Wall -Wextra -pedantic -DWIN32_LEAN_AND_MEAN
LDFLAGS  ?= -s

# user32    : SetWindowsHookEx, SendInput, GetAsyncKeyState, SystemParametersInfo
# winmm     : timeBeginPeriod, timeEndPeriod
# advapi32  : RegOpenKeyEx, RegSetValueEx, RegDeleteValue, RegQueryValueEx
LDLIBS   ?= -luser32 -lwinmm -ladvapi32

# Optional: embed version at compile time:
#   mingw32-make KR2_VERSION=1.2.3
ifdef KR2_VERSION
CFLAGS += -DKR2_VERSION=\"$(KR2_VERSION)\"
endif

TARGET := kr2.exe
SRC    := kr2.c

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) $(SRC) -o $@ $(LDFLAGS) $(LDLIBS)

clean:
	rm -f $(TARGET)

.PHONY: all clean
