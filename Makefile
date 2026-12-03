CC = gcc
CFLAGS = -std=c11 -Wall -Wextra -Werror -O2
SRCS = src/lexer.c src/parser.c src/checker.c src/codegen.c src/main.c
SELFHOST_SRCS = selfhost/arena.ce selfhost/file.ce selfhost/ast.ce selfhost/lexer.ce \
                selfhost/parser.ce selfhost/checker.ce selfhost/codegen.ce selfhost/main.ce

STAGE0 = build/ce_stage0.exe
STAGE1 = build/ce_stage1.exe
TARGET = ce.exe

all: $(TARGET)

stage0: $(STAGE0)

$(STAGE0): $(SRCS) src/ce.h
	@if not exist build mkdir build
	$(CC) $(CFLAGS) -o $(STAGE0) $(SRCS)

$(STAGE1): $(STAGE0) $(SELFHOST_SRCS)
	$(STAGE0) build selfhost/main.ce -o $(STAGE1) -O2

$(TARGET): $(STAGE1) $(SELFHOST_SRCS)
	$(STAGE1) build selfhost/main.ce -o $(TARGET) -O2

sdk: $(TARGET) sdk/README.md LICENSE build_sdk.ps1
	powershell -ExecutionPolicy Bypass -File ./build_sdk.ps1

clean:
	rm -f $(TARGET) build/*.c build/*.h build/*.exe .ce_tmp/*.c .ce_tmp/*.h .ce_tmp/*.o .ce_tmp/*.hash

.PHONY: all stage0 sdk clean
