#!/bin/bash
# Локальная сборка без системных пакетов -dev (на ИКС-99 их нет и root не нужен).
# Заголовки curl берутся из исходников 8.5.0, заголовки ncurses - из распакованного
# пакета libncurses-dev; линковка идёт напрямую на работающие в системе .so.
# Требуется: g++, make (есть), доступ к зеркалу apt для скачивания .deb.
B=/home/user/dsh-work/tmp-sborka-sysmon
NCU=$B/kopnie/libncurses-dev_6.4+20240113-1ubuntu2.2_amd64.deb.d/usr/include
g++ -std=c++17 -Wall -Wextra -O2 -DNCURSES_WIDECHAR=1 \
  -I include -I "$B/curl-include" -I "$NCU" \
  src/*.cpp \
  /usr/lib/x86_64-linux-gnu/libcurl.so.4 \
  /usr/lib/x86_64-linux-gnu/libncursesw.so.6 \
  /usr/lib/x86_64-linux-gnu/libtinfo.so.6 \
  -o "$1"
