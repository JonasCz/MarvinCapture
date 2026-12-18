# MarvinCapture FX2 firmware (sdcc 4.x, mcs51). SPDX-License-Identifier: AGPL-3.0-or-later
#
#   make                      all four images: {marvin56,deluxe} x {full,minimal}
#   make BOARD=marvin56 VARIANT=full one      a single image
#   make test                 host unit tests (cc), descriptor/memory checks, static write
#                             audit, ucsim run of all four images
#   make clean
#
# Output per image in build/<board>-<variant>/: fx2fw.ihx, fx2fw.bin (flat RAM
# image from 0x0000, what pinnacle_fx2_download() writes), fx2fw.map, and
# fx2fw_<board>_<variant>.c/.h (byte array + length for the host to embed).

SDCC    ?= sdcc
SDAS    ?= sdas8051
PYTHON  ?= python3
CC      ?= cc
BOARD   ?= marvin56
VARIANT ?= full
EEPROM  := ../docs/datasheets/fx2-eeprom/ee700.bin
EXTRACT := ../scripts/re/fx2_desc_extract.py

# Memory map (docs/handoff/fx2-own-firmware.md section 4). One map for both
# boards, so every image fits the original FX2 of the Deluxe (CY7C68013-100AC, confirmed
# from a board photo: 8 KB main RAM 0x0000-0x1FFF); mkimage.py fails the build otherwise.
XRAM_SIZE := 0x0200
HOME_LOC  := 0x01D0

ifeq ($(BOARD),marvin56)
# FX2LP (CY7C68013A, 16 KB): xdata at the top of the 16 KB, code below it. Moved up
# from the shared 0x1E00 map for the LED engine (fx2-own-firmware.md section 4).
CODE_SIZE := 0x3E00
XRAM_LOC  := 0x3E00
RAM_TOP   := 0x4000
BOARD_ID := 0
DESC_PATCH := --pid 0x0212 --hs-attr 0x80 --hs-power 0xc8
else ifeq ($(BOARD),deluxe)
# original FX2 (CY7C68013-100AC, 8 KB): everything below 0x2000
CODE_SIZE := 0x1E00
XRAM_LOC  := 0x1E00
RAM_TOP   := 0x2000
BOARD_ID := 1
DESC_PATCH := --pid 0x0206 --hs-attr 0xc0 --hs-power 0x00
else
$(error BOARD must be marvin56 or deluxe)
endif
ifeq ($(VARIANT),full)
VFULL := 1
SRCS := main.c usb.c ep1.c policy.c delay.c i2c.c fpga.c ports.c
else ifeq ($(VARIANT),minimal)
VFULL := 0
SRCS := main.c usb.c ep1.c policy.c delay.c
else
$(error VARIANT must be full or minimal)
endif

# LED engine (src/led.c, led_pat.c): boards with an LED, full variant (board.h
# LED_ENGINE). Its Timer 2 vector 0x002B is patched into the generated
# startup.asm (RETI -> LJMP _led_isr); every other image keeps all RETIs.
LED := 0
ifeq ($(BOARD)-$(VARIANT),marvin56-full)
LED := 1
SRCS += led.c led_pat.c
endif

OUT    := build/$(BOARD)-$(VARIANT)
NAME   := fx2fw_$(BOARD)_$(VARIANT)
CFLAGS := -mmcs51 --std-c11 -Iinclude -Isrc -DBOARD=$(BOARD_ID) -DVARIANT_FULL=$(VFULL) $(EXTRA_CFLAGS)
LFLAGS := -mmcs51 --code-size $(CODE_SIZE) --xram-loc $(XRAM_LOC) --xram-size $(XRAM_SIZE) \
          --iram-size 0x100 -Wl-bHOME=$(HOME_LOC)
RELS   := $(addprefix $(OUT)/,$(SRCS:.c=.rel)) $(OUT)/startup.rel

.PHONY: all one test clean
all:
	@for b in marvin56 deluxe; do for v in full minimal; do \
	  $(MAKE) --no-print-directory BOARD=$$b VARIANT=$$v one || exit 1; done; done

one: $(OUT)/$(NAME).c
	$(PYTHON) -I tools/static_check.py $(OUT) $(BOARD_ID) $(VARIANT)

$(OUT):
	mkdir -p $@

$(OUT)/startup.asm: $(EEPROM) $(EXTRACT) tools/led_vector.py | $(OUT)
	$(PYTHON) -I $(EXTRACT) $(EEPROM) --check --asm $@ $(DESC_PATCH)
ifeq ($(LED),1)
	$(PYTHON) -I tools/led_vector.py $@
endif

$(OUT)/startup.rel: $(OUT)/startup.asm
	$(SDAS) -plosgff $@ $<

$(OUT)/%.rel: src/%.c src/*.h include/*.h | $(OUT)
	$(SDCC) $(CFLAGS) -c $< -o $@ 2>&1 | tee $(OUT)/$*.log; \
	  if grep -qi warning $(OUT)/$*.log; then echo "warnings in $<"; exit 1; fi; test -f $@

# startup.rel (generated) declares the areas in sdcc order and supplies what a C main()
# module would: GSFINAL jump, RAM-clear/XINIT hooks, the stack area.
$(OUT)/fx2fw.ihx: $(RELS)
	$(SDCC) $(LFLAGS) $^ -o $@

$(OUT)/$(NAME).c: $(OUT)/fx2fw.ihx tools/mkimage.py
	$(PYTHON) -I tools/mkimage.py $(OUT)/fx2fw.ihx --map $(OUT)/fx2fw.map --name $(NAME) \
	  --code-size $(CODE_SIZE) --xram-loc $(XRAM_LOC) --xram-size $(XRAM_SIZE) --ram-top $(RAM_TOP) \
	  --bin $(OUT)/fx2fw.bin --c $(OUT)/$(NAME).c --h $(OUT)/$(NAME).h
	$(PYTHON) -I $(EXTRACT) $(EEPROM) --verify-bin $(OUT)/fx2fw.bin --map $(OUT)/fx2fw.map $(DESC_PATCH)

build/test_policy_%: tests/test_policy.c src/policy.c src/policy.h src/board.h include/fx2fw_proto.h
	mkdir -p build
	$(CC) -std=c99 -Wall -Wextra -Werror -Iinclude -Isrc -DBOARD=$* -o $@ tests/test_policy.c src/policy.c

build/test_led: tests/test_led.c src/led_pat.c src/led_pat.h include/fx2fw_proto.h
	mkdir -p build
	$(CC) -std=c99 -Wall -Wextra -Werror -Iinclude -Isrc -o $@ tests/test_led.c src/led_pat.c

build/test_ports_isr: tests/test_ports_isr.c
	mkdir -p build
	$(CC) -std=c99 -Wall -Wextra -Werror -o $@ tests/test_ports_isr.c

test: build/test_policy_0 build/test_policy_1 build/test_led build/test_ports_isr all
	./build/test_policy_0
	./build/test_policy_1
	./build/test_led
	./build/test_ports_isr
	$(PYTHON) -I tools/static_check.py --selftest build/marvin56-full
	$(PYTHON) -I $(EXTRACT) $(EEPROM) --check --compare ../docs/datasheets/fx2-eeprom/ee500.bin
	@# mkimage.py must refuse a non-empty XINIT (the start-up would write __XPAGE to SFR 0xA0 = IOC)
	sed 's/00000000  l_XINIT/00000004  l_XINIT/' build/marvin56-full/fx2fw.map > build/neg_xinit.map
	cp build/marvin56-full/fx2fw.mem build/neg_xinit.mem
	! $(PYTHON) -I tools/mkimage.py build/marvin56-full/fx2fw.ihx --map build/neg_xinit.map --name neg \
	  --code-size $(CODE_SIZE) --xram-loc $(XRAM_LOC) --xram-size $(XRAM_SIZE) --ram-top $(RAM_TOP) \
	  --bin build/neg.bin --c build/neg.c --h build/neg.h > build/neg_xinit.log
	grep -q 'XINIT is 4 bytes' build/neg_xinit.log
	$(PYTHON) -I tools/sim_test.py build/marvin56-full 0 full
	$(PYTHON) -I tools/sim_test.py build/marvin56-minimal 0 minimal
	$(PYTHON) -I tools/sim_test.py build/deluxe-full 1 full
	$(PYTHON) -I tools/sim_test.py build/deluxe-minimal 1 minimal

clean:
	rm -rf build
