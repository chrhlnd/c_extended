CC = gcc
CFLAGS = -std=c11 -Wall -Wextra -Werror -O2
SRCS = src/lexer.c src/parser.c src/checker.c src/codegen.c src/main.c
TARGET = ce.exe

all: $(TARGET)

$(TARGET): $(SRCS) src/ce.h
	$(CC) $(CFLAGS) -o $(TARGET) $(SRCS)

clean:
	rm -f $(TARGET) build/*.c build/*.exe

.PHONY: all clean
