main: main.c
	cc ./main.c -Wall -Wextra -Wswitch-enum `pkg-config fuse3 --cflags --libs` -o main
