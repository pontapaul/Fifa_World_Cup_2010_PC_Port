#!/bin/sh
# Launcher for desktop entries and Steam shortcuts: the game resolves its data
# and libraries relative to its own folder, so start it from there.
cd "$(dirname "$(readlink -f "$0")")" || exit 1
exec "./FIFA World Cup 2010" "$@"
