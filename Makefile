build: main.c
	cc ./main.c -Wall -Wextra -Wswitch-enum $(shell pkg-config fuse3 --cflags --libs) -lsqlite3 -O2 -o main

run: build
	./main /home/pigeon/HDD/code/medSoft /home/pigeon/HDD/code/probe/fuse/.proxy/medsoft_local .proxy/medsoft

stop:
	fusermount3 -u .proxy/medsoft
