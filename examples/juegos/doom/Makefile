# doom: Doom (doomgeneric + Freedoom) in the board's terminal, drawn with
# coloured half-block characters.  Waveshare ESP32-P4-WIFI6, Linux NOMMU.
#
# On Linux, WSL2 (Windows) or macOS (re-runs in the Linux VM): see ../../host.mk
#   sh ../../terceros/descargar.sh doomgeneric freedoom   once: engine + game data
#   make                 compile doom-p4
#   make wad             freedoom1-e1.wad: episode 1, trimmed, with P4HDRS (needs python3)
#   make deploy          copy doom-p4 and the doom launcher to $(DESTINO)
#   make deploy-wad      copy freedoom1-e1.wad to $(JUEGO) (12.7 MB: ~9 min on the microSD)
#   make clean
# Variables: PLACA=stamp-p4.local USUARIO=m5 DESTINO=/home/m5/bin JUEGO=/home/m5/doom
#
# The doomgeneric sources are copied to build/src and doom-p4.patch applied:
#   i_system.c   zone of 4 MB (down to 3); the board's pool refuses 5 MB
#   r_data.c     start-up reads patch/sprite headers from the P4HDRS lump
#   s_sound.c    no music lumps in the trimmed WAD: carry on without them
#   w_file_stdc.c  count bytes read from the WAD (-stats)
#   g_game.c     -demoprecache: load the level's graphics in demos too

include ../../host.mk

JUEGO ?= /home/$(USUARIO)/doom
DG := ../../terceros/doomgeneric/doomgeneric
FREEDOOM := ../../terceros/freedoom/freedoom-0.13.0/freedoom1.wad

DOOM_OBJS := dummy am_map doomdef doomstat dstrings d_event d_items d_iwad \
	d_loop d_main d_mode d_net f_finale f_wipe g_game hu_lib hu_stuff info \
	i_cdmus i_endoom i_joystick i_scale i_sound i_system i_timer memio m_argv \
	m_bbox m_cheat m_config m_controls m_fixed m_menu m_misc m_random \
	p_ceilng p_doors p_enemy p_floor p_inter p_lights p_map p_maputl p_mobj \
	p_plats p_pspr p_saveg p_setup p_sight p_spec p_switch p_telept p_tick \
	p_user r_bsp r_data r_draw r_main r_plane r_segs r_sky r_things sha1 \
	sounds statdump st_lib st_stuff s_sound tables v_video wi_stuff \
	w_checksum w_file w_main w_wad z_zone w_file_stdc i_input i_video \
	doomgeneric
OBJS := $(addprefix build/obj/,$(addsuffix .o,$(DOOM_OBJS))) build/obj/doomgeneric_p4term.o

DCFLAGS := -Os -fPIC -std=gnu99 -fno-strict-aliasing -ffunction-sections -fdata-sections \
	-Wno-unused-result -D_FILE_OFFSET_BITS=64 -DNORMALUNIX -DLINUX -D_DEFAULT_SOURCE \
	-DCMAP256 -DDOOMGENERIC_RESX=320 -DDOOMGENERIC_RESY=200 -Ibuild/src

.PHONY: all wad clean deploy deploy-wad

ifeq ($(EN_VM),1)

all:
	$(call vm_rerun,all)

clean:
	$(call vm_rerun,clean)

else

all: doom-p4

build/src/.ok: doom-p4.patch
	@test -f $(DG)/d_main.c || { echo "missing doomgeneric: run sh ../../terceros/descargar.sh doomgeneric" >&2; exit 1; }
	rm -rf build/src && mkdir -p build/src build/obj
	cp $(DG)/*.c $(DG)/*.h build/src/
	patch -s -d build/src -p1 < doom-p4.patch
	touch $@

build/obj/%.o: build/src/.ok
	$(call need_cc,$(CC))
	$(CC) $(DCFLAGS) -c build/src/$*.c -o $@

build/obj/doomgeneric_p4term.o: doomgeneric_p4term.c build/src/.ok
	$(CC) $(DCFLAGS) -Wall -c $< -o $@

doom-p4: $(OBJS)
	$(CC) $(DCFLAGS) $(OBJS) -o $@ -Wl,--gc-sections -Wl,-elf2flt=-r -static
	$(FLTHDR) -s 65536 $@
	rm -f $@.gdb
	$(call show_ram,$@)

clean:
	rm -rf build doom-p4 doom-p4.gdb

endif

# The WAD is made on the computer (python3), not in the VM.
wad: freedoom1-e1.wad

freedoom1-e1.wad: trim_wad.py
	@test -f $(FREEDOOM) || { echo "missing Freedoom: run sh ../../terceros/descargar.sh freedoom" >&2; exit 1; }
	python3 trim_wad.py $(FREEDOOM) $@ --episodes 1

deploy: all
	ssh $(SSH_OPTS) $(USUARIO)@$(PLACA) 'mkdir -p $(DESTINO)'
	$(SCP) $(SSH_OPTS) doom-p4 doom $(USUARIO)@$(PLACA):$(DESTINO)/
	ssh $(SSH_OPTS) $(USUARIO)@$(PLACA) 'cd $(DESTINO) && chmod 755 doom-p4 doom; sync'
	@echo "copied doom-p4 and doom to $(USUARIO)@$(PLACA):$(DESTINO)"

deploy-wad: freedoom1-e1.wad
	ssh $(SSH_OPTS) $(USUARIO)@$(PLACA) 'mkdir -p $(JUEGO)'
	@echo "copying 12.7 MB to the microSD: about 9 minutes"
	$(SCP) $(SSH_OPTS) freedoom1-e1.wad $(USUARIO)@$(PLACA):$(JUEGO)/
	ssh $(SSH_OPTS) $(USUARIO)@$(PLACA) 'sync'
	@echo "copied freedoom1-e1.wad to $(USUARIO)@$(PLACA):$(JUEGO)"
