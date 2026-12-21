ifeq ($(origin CC),default)
CC := clang
endif
CFLAGS ?= -O2 -Wall -Wextra -std=c11 -D_XOPEN_SOURCE=700
LDFLAGS ?=

SRCS = src/main.c src/path_map.c src/elf_reloc.c src/fs_reloc.c src/selfsign.c src/wrap.c
OBJS = $(SRCS:.c=.o)
TARGET = apt-ohos

.PHONY: all clean

all: $(TARGET)

src/selfsign.o: src/selfsign.c
	$(CC) $(CFLAGS) -DSELFSIGN_AS_LIBRARY -Wno-unused-function -c $< -o $@

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) $(OBJS) -o $@ $(LDFLAGS)
	@if command -v selfsign >/dev/null 2>&1; then \
		selfsign --force $@ >/dev/null 2>&1 || true; \
	fi

clean:
	rm -f $(OBJS) $(TARGET)
