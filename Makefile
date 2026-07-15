build: main.c
	cc ./main.c -Wall -Wextra -Wswitch-enum $(shell pkg-config fuse3 --cflags --libs) -o main

run: build
	./main /home/pigeon/HDD/code/probe/odin-error -f ./mnt
