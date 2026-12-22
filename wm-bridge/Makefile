CC ?= /opt/apt-ohos/usr/bin/gcc
CFLAGS ?= -O2 -Wall -Wextra -std=gnu11
LDFLAGS ?= -lX11 -lXext -lXcomposite -lXdamage -lXfixes -lXtst -lm

all: apt-ohos-wm-bridge

apt-ohos-wm-bridge: apt-ohos-wm-bridge.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

clean:
	rm -f apt-ohos-wm-bridge
