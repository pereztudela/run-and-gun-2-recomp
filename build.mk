# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Tommy McLeroy. Part of cps2recomp.
#
# Build rules for one game (included by the top-level Makefile with GAME and ROM set).
#
#   make            translate the game's code to C++ and build the game (build/$(GAME)/$(GAME))
#   make run        run it (windowed)
#   make record     run it and add the places it reaches by computed jumps to the entries files
#   make explore    find more of the game's code by made-up play and add it to entries.txt*
#   make check-blocks  every translated block beside the interpreter (registers, cycles, writes)
#   make clean      remove build/$(GAME)
#
# Per-game data lives in games/$(GAME)/ (game.cfg, entries.txt, entries.txt.z80: the addresses where the game's
# code was seen to start, which the translator starts from); generated files in work/$(GAME)/ (decrypted program,
# generated code, settings memory); builds in build/$(GAME)/. The ROM set is never part of the repository:
# ROM points at your own folder of its files.

CR ?= .
CFG := python3 $(CR)/tools/gamecfg.py
WORK := work/$(GAME)
B := build/$(GAME)
GEN := $(WORK)/gen
PORT := $(B)/$(GAME)
export GAME B

ROM ?= rom/$(GAME)
FRAMES ?= 3000
RUN_ARGS = --rom "$(ROM)" --eeprom $(WORK)/eeprom.bin --settings $(WORK)/settings.ini --record-entries $(ENTRIES)

PROGRAM := $(WORK)/program.bin
# The entries files: the addresses the game's code was seen to reach by computed jumps (68000; .z80: the sound
# program's). The repository's lists (TRACKED) are added to this tree's (ENTRIES, where runs note what they reach)
# before each translation, and record/explore add this tree's back to the repository's.
ENTRIES := $(WORK)/entries.txt
TRACKED := games/$(GAME)/entries.txt
KEEP_ENTRIES = $(CR)/tools/merge_entries.sh $(TRACKED) $(ENTRIES) && $(CR)/tools/merge_entries.sh $(TRACKED).z80 $(ENTRIES).z80

HOOK_SOURCES := games/$(GAME)/src

.PHONY: all configure port gen run record explore check-blocks clean
all: port

# Generated code: the game's program as C++ (tools/recomp.py). It is made from the deciphered program, which
# the port itself writes; so the first build of a fresh tree is an interpreter-only one, and is done twice.
gen:
	@mkdir -p $(GEN)
	@$(CR)/tools/merge_entries.sh -q $(ENTRIES) $(TRACKED); $(CR)/tools/merge_entries.sh -q $(ENTRIES).z80 $(TRACKED).z80
	@$(CFG) --header $(GEN)/game_info.h $(GAME)
	@region=$$($(CFG) region_at $(GAME)); if [ -n "$$region" ]; then printf '%X\n' $$((0x$$region + 6)); fi > $(GEN)/region_hooks.txt
	@$(CFG) video_palette_commit $(GAME) | tr ' |' '\n\n' | cut -d: -f1 | grep . > $(GEN)/video_hooks.txt || true
	@$(CFG) video_writes $(GAME) | tr ' |' '\n\n' | grep . > $(GEN)/video_watches.txt || true
	@commit=$$($(CFG) video_palette_commit $(GAME) | cut -d: -f1); if [ -n "$$commit" ]; then printf '%06X\n%06X\n' $$((0x$$commit)) $$((0x$$commit + 8)) >> $(GEN)/video_watches.txt; fi
	@if [ -f $(PROGRAM) ]; then \
		python3 $(CR)/tools/recomp.py --program $(PROGRAM) --entries $(ENTRIES) --out $(GEN) \
			--limit $(shell $(CFG) code_end $(GAME)) --list $(WORK)/program.lst \
			--guess $(WORK)/guessed.txt --data $(PROGRAM).data \
			--hook-sources "$(HOOK_SOURCES)" --places games/$(GAME)/family.h --hooks $(GEN)/graft_data_hooks.txt:$(GEN)/region_hooks.txt:$(GEN)/video_hooks.txt --watches $(GEN)/video_watches.txt; \
	fi
	@if [ -f $(PROGRAM).z80 ]; then \
		python3 $(CR)/tools/recompz80.py --program $(PROGRAM).z80 --entries $(ENTRIES).z80 --out $(GEN) \
			--list $(WORK)/sound.lst $(if $(wildcard $(PROGRAM).z80ops),--opcodes $(PROGRAM).z80ops); \
	fi

configure:
	@cmake -S $(CR) -B $(B) -G Ninja -DCMAKE_BUILD_TYPE=Release -DGAME=$(GAME) \
	  -DGAME_DIR=$(CURDIR)/games/$(GAME) -DWORK_DIR=$(CURDIR)/work/$(GAME) > /dev/null

port: gen configure
	@ninja -C $(B) $(GAME)
	@if [ -z "$(NO_ROM)" ] && { [ ! -f $(PROGRAM).z80 ] || { [ -n "$(EXTRA_SET)" ] && [ ! -f $(PROGRAM).extra ]; }; }; then \
		$(PORT) --rom "$(ROM)" --dump-program $(PROGRAM) && $(MAKE) --no-print-directory port; fi

run: port
	$(PORT) $(RUN_ARGS) $(ARGS)

# Run the game and add the places it reaches by computed jumps to the entries file; 'make' then translates
# from those too (ARGS="--headless --frames 20000 --auto 1")
record: port
	$(PORT) $(RUN_ARGS) --stats $(ARGS)
	@$(KEEP_ENTRIES)

# Find more of the game's code by playing it with made-up input, translating what each round found
# before the next, and add it to games/$(GAME)/entries.txt*
explore: port
	@$(CR)/tools/explore.sh 1 6 12000
	@$(MAKE) --no-print-directory port
	@$(CR)/tools/explore.sh 10 12 40000
	@$(MAKE) --no-print-directory port
	@AUTO=":400:1" $(CR)/tools/explore.sh 30 12 60000
	@$(CR)/tools/explore.sh 50 6 30000 --test-switch 600:30000
	@$(KEEP_ENTRIES)
	@$(MAKE) --no-print-directory port

# Every translated block beside the interpreter, compared (FRAMES=n, MOVIE=path or ARGS=...)
check-blocks: gen configure
	@ninja -C $(B) $(GAME)-check
	$(B)/$(GAME)-check --rom "$(ROM)" --headless --cpu check --frames $(FRAMES) --stats $(if $(MOVIE),--movie $(MOVIE)) $(ARGS)

clean:
	rm -rf $(B)
