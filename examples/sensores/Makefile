# presencia: presence from an HLK-LD2410C radar (OUT on GPIO22), libgpiod 2.
#
# On Linux, WSL2 (Windows) or macOS (re-runs in the Linux VM): see ../host.mk
#   make                 compile ./presencia
#   make deploy          copy it to $(DESTINO) on the board
#   make clean
# libgpiod comes from the Buildroot build of the image ($(BUILDROOT_OUT)/staging),
# so this one needs ~/ws-out/buildroot, not only the C++ toolchain.
# Needs the DTB with the header SPI disabled (GPIO22 is its MOSI otherwise).
# Variables: PLACA=stamp-p4.local USUARIO=m5 DESTINO=/home/m5/bin (more in ../host.mk)

include ../host.mk

SYSROOT ?= $(BUILDROOT_OUT)/staging

.PHONY: all clean deploy

ifeq ($(EN_VM),1)

all:
	$(call vm_rerun,all)

clean:
	$(call vm_rerun,clean)

else

all: presencia

presencia: presencia.c
	$(call need_cc,$(CC))
	@test -f $(SYSROOT)/usr/include/gpiod.h || { echo "missing libgpiod: $(SYSROOT)/usr/include/gpiod.h (build the image, docs/COMPILAR.md)" >&2; exit 1; }
	$(CC) -Os -fPIC -Wall -I$(SYSROOT)/usr/include $< -o $@ \
	  -L$(SYSROOT)/usr/lib -Wl,-elf2flt=-r -lgpiod
	$(FLTHDR) -s 65536 $@
	rm -f $@.gdb
	$(call show_ram,$@)

clean:
	rm -f presencia presencia.gdb

endif

deploy: all
	ssh $(SSH_OPTS) $(USUARIO)@$(PLACA) 'mkdir -p $(DESTINO)'
	$(SCP) $(SSH_OPTS) presencia $(USUARIO)@$(PLACA):$(DESTINO)/
	@echo "copied presencia to $(USUARIO)@$(PLACA):$(DESTINO)"
