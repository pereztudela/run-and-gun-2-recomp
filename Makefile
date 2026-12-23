# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Tommy McLeroy. Part of cps2recomp.
#
# Build rules for Run and Gun 2 Recomp (adapted from cps2recomp).
#
# The game's ROM set is the player's own: put it in rom/<id>/ or pass ROM=/path/to/rom/<id>
# (the ROM is never part of the repository). From MSYS2 UCRT64:
#
#   make GAME=rungun2 ROM=/path/to/rom/rungun2 NO_APP=1   translate and build (interpreter pass, then translated)
#   make GAME=rungun2 run                                run it
#   make GAME=rungun2 record [ARGS="..."]                play headless and add reachable code addresses
#   make GAME=rungun2 explore                            find more code addresses by made-up play
#   make GAME=rungun2 check-blocks                       compare translated blocks against the interpreter
#   make GAME=rungun2 clean                              remove build/rungun2
#
# For the GPU RIFE build use ./compilar.sh (see README.md).

GAMES := $(notdir $(patsubst %/game.cfg,%,$(wildcard games/*/game.cfg)))

ifdef GAME

CR := .
ROM ?= rom/$(GAME)
export ROM
include build.mk

else

.PHONY: clean
clean:
	rm -rf build work

endif
