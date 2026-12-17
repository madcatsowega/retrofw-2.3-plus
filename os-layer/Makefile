CC       = /home/sean/retrofw-dev/sdk-2.3/bin/mipsel-RetroFW-linux-uclibc-gcc
STRIP    = /home/sean/retrofw-dev/sdk-2.3/bin/mipsel-RetroFW-linux-uclibc-strip
CFLAGS   = -O2 -Wall -Wextra -std=gnu11 -D_GNU_SOURCE
HOST_CC  = gcc

all: rs97-qamd rs97-toast

rs97-qamd: rs97_qamd.c jz_osd0.h font8x8.h
	$(CC) $(CFLAGS) -o $@ rs97_qamd.c
	$(STRIP) --strip-unneeded $@

rs97-toast: rs97_toast.c rs97_resume.h
	$(CC) $(CFLAGS) -o $@ rs97_toast.c
	$(STRIP) --strip-unneeded $@

host-test: rs97_qamd.c jz_osd0.h font8x8.h
	$(HOST_CC) -O2 -Wall -Wextra -std=gnu11 -D_GNU_SOURCE -DRS97_HOST_TEST -o rs97-qamd-host rs97_qamd.c

clean:
	rm -f rs97-qamd rs97-toast rs97-qamd-host preview_*.ppm preview_*.png
