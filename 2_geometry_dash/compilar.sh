#!/bin/sh
# Compila o Geometry Dash no Linux da DE1-SoC (HPS).
set -eu
cd "$(dirname "$0")"
gcc -std=c99 -O2 -Wall -Wextra -o geometry_dash geometry_dash.c gpu_driver.c gpu_asm.S -lm
echo "OK. Rode com:  sudo ./geometry_dash"
