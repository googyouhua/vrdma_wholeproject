# SPDX-License-Identifier: BSD-3-Clause
# Standalone hybrid fabric POC — does NOT touch vhost-rdma-v15 meson build.

CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -Werror
CPPFLAGS += -I.

ROUTER_SRCS = hybrid_router.c hybrid_fabric_dispatch.c
ROUTER_OBJS = $(ROUTER_SRCS:.c=.o)

.PHONY: all clean test smoke run-test

all: test smoke

test: test_hybrid_router
	./test_hybrid_router

smoke: smoke_hybrid
	./smoke_hybrid

test_hybrid_router: test_hybrid_router.o $(ROUTER_OBJS)
	$(CC) $(CFLAGS) -o $@ $^

smoke_hybrid: smoke_main.o $(ROUTER_OBJS)
	$(CC) $(CFLAGS) -o $@ $^

%.o: %.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

run-test: test smoke
	VRDMA_HYBRID_MIDDLE_POLICY=tcp ./smoke_hybrid --sizes 64,4096,8192,65536,262144

clean:
	rm -f $(ROUTER_OBJS) test_hybrid_router.o smoke_main.o test_hybrid_router smoke_hybrid
