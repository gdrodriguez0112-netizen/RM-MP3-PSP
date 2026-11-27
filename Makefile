TARGET = M17_Player
OBJS = main.o

CFLAGS = -O2 -G0 -Wall -I$(shell psp-config --psp-prefix)/include
CXXFLAGS = $(CFLAGS) -fno-exceptions -fno-rtti
ASFLAGS = $(CFLAGS)

LIBS = -lSDL -lavformat -lavcodec -lswscale -lavutil -lz -lm -lpspgu -lpspaudio -lpspctrl

EXTRA_TARGETS = EBOOT.PBP
PSP_EBOOT_TITLE = Reproductor M17

PSPSDK=$(shell psp-config --pspsdk-path)
include $(PSPSDK)/lib/build.mak
