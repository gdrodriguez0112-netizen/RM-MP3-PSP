TARGET = Reproductor
OBJS = main.o

CFLAGS = -O2 -G0 -Wall -std=gnu99
CXXFLAGS = $(CFLAGS) -fno-exceptions -fno-rtti
ASFLAGS = $(CFLAGS)

LIBS = -lpspmp3 -lpspaudio -lpspjpeg -lm

EXTRA_TARGETS = EBOOT.PBP
PSP_EBOOT_TITLE = Reproductor

PSPSDK = $(shell psp-config --pspsdk-path)
include $(PSPSDK)/lib/build.mak
