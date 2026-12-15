#!/usr/bin/env bash
set -oue pipefail

gcc -O2 -Wall -o /usr/bin/slate-pen-stabilizer /usr/src/slate-pen-stabilizer.c -lm
chmod 0755 /usr/bin/slate-pen-stabilizer
