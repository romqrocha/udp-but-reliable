CC := gcc
CFLAGS := -std=c17 -Wall -Wextra -Wpedantic -ggdb

.PHONY: all build clean perfect delay loss corruption combined

perfect: build
	build/network --loss 0 --delay 0 --corrupt 0 --max-delay-ms 0 --seed 7005 --listen-port 9000 --server-ip 127.0.0.1 --server-port 9001

delay: build
	build/network --loss 0 --delay 1 --corrupt 0 --max-delay-ms 1000 --seed 7005 --listen-port 9000 --server-ip 127.0.0.1 --server-port 9001

loss: build
	build/network --loss 0.50 --delay 0.10 --corrupt 0 --max-delay-ms 300 --seed 7005 --listen-port 9000 --server-ip 127.0.0.1 --server-port 9001

corruption: build
	build/network --loss 0 --delay 0.10 --corrupt 0.50 --max-delay-ms 300 --seed 7005 --listen-port 9000 --server-ip 127.0.0.1 --server-port 9001

combined: build
	build/network --loss 0.10 --delay 0.50 --corrupt 0.05 --max-delay-ms 500 --seed 7005 --listen-port 9000 --server-ip 127.0.0.1 --server-port 9001

all: build
	build/network --listen-port 9000 --server-ip 127.0.0.1 --server-port 9001 --loss 0.10 --delay 1 --corrupt 0.10 --max-delay-ms 500 --seed 42

build: network udp_server udp_client

network: src/network.c
	$(CC) $(CFLAGS) -o build/network src/network.c

udp_server: src/udp_server.c src/common.c
	$(CC) $(CFLAGS) -o build/udp_server src/udp_server.c src/common.c

udp_client: src/udp_client.c src/common.c
	$(CC) $(CFLAGS) -o build/udp_client src/udp_client.c src/common.c

clean:
	rm -rf build/*
