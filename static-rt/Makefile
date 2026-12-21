ifeq ($(origin CC),default)
CC := /storage/Users/currentUser/.harmonybrew/bin/clang
endif

TARGET = ld-static-apt-ohos.so

CFLAGS = -O2 -Wall -Wextra -std=c11 -fPIE -fvisibility=hidden -nostdlib -fno-builtin \
         -fno-stack-protector -mgeneral-regs-only
LDFLAGS = -shared -Wl,-e,_start -Wl,-Bsymbolic -Wl,--no-undefined

.PHONY: all clean

all: $(TARGET)

$(TARGET): ld_static.c
	$(CC) $(CFLAGS) $(LDFLAGS) ld_static.c -o $(TARGET)
	@READELF=$$(command -v readelf 2>/dev/null || command -v /opt/apt-ohos/usr/bin/readelf 2>/dev/null || true); \
	if [ -n "$$READELF" ] && "$$READELF" -r $(TARGET) | grep -q 'R_AARCH64_'; then \
		echo "ERROR: $(TARGET) MUST have zero dynamic relocations!" >&2; \
		"$$READELF" -r $(TARGET) >&2; \
		rm -f $(TARGET); \
		exit 1; \
	fi
	@if command -v selfsign >/dev/null 2>&1; then \
		selfsign --force $(TARGET) >/dev/null 2>&1 || true; \
	fi

clean:
	rm -f $(TARGET)
