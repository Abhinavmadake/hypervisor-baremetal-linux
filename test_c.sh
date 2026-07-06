#!/bin/bash
set -e

echo "Compiling bootloader..."
clang -arch arm64 -c boot.s -o boot.o

echo "Compiling C kernel..."
clang -arch arm64 -ffreestanding -fno-stack-protector -mno-implicit-float -c kernel.c -o kernel.o

echo "Linking into a Mach-O Executable..."
ld -static -e _start boot.o kernel.o -o kernel.macho || true

echo "Let's check the layout of __TEXT,__text:"
otool -tV kernel.macho || echo "otool failed"
