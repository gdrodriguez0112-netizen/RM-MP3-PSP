#include <pspkernel.h>
#include <pspdebug.h>
#include <pspdisplay.h>
#include <pspctrl.h>
#include <pspaudio.h>
#include <pspmp3.h>
#include <psputility.h>
#include <pspiofilemgr.h>
#include <string.h>
#include <stdio.h>

PSP_MODULE_INFO("Reproductor", 0, 1, 0);
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER);

#define printf pspDebugScreenPrintf
#define MAXT 256

static char paths[MAXT][256];
static int count = 0, sel = 0, playing = -1, paused = 0, vol = 0x6000;
static char msg[96] = "";

/* ---- salida limpia con el boton HOME ---- */
static int exit_cb(int a, int b, void *c) { sceKernelExitGame(); return 0; }
static int cb_thread(SceSize a, void *p) {
    int id = sceKernelCreateCallback("exit", exit_cb, NULL);
    sceKernelRegisterExitCallback(id);
    sceKernelSleepThreadCB();
    return 0;
}
static void setup_callbacks(void) {
    int t = sceKernelCreateThread("cb", cb_thread, 0x11, 0xFA0, 0, 0);
    if (t >= 0) sceKernelStartThread(t, 0, 0);
}

/* ---- lista de MP3 ---- */
static void scan(const char *dir) {
    SceUID d = sceIoDopen(dir);
    if (d < 0) return;
    SceIoDirent e;
    memset(&e, 0, sizeof(e));
    while (sceIoDread(d, &e) > 0 && count < MAXT) {
        if (!FIO_S_ISDIR(e.d_stat.st_mode)) {
            int n = strlen(e.d_name);
            if (n > 4 && (strcmp(e.d_name + n - 4, ".mp3") == 0 || strcmp(e.d_name + n - 4, ".MP3") == 0))
                snprintf(paths[count++], 256, "%s/%s", dir, e.d_name);
        }
        memset(&e, 0, sizeof(e));
    }
    sceIoDclose(d);
}

/* ---- reproduccion MP3 (sceMp3) ---- */
static unsigned char mp3Buf[16 * 1024] __attribute__((aligned(64)));
static short pcmBuf[16 * (1152 / 2)] __attribute__((aligned(64)));
static SceUID fd = -1;
static int h = -1, rate = 44100;
static int src_ok = 0, src_rate = 0, src_samples = 0; /* canal de audio reservado una sola vez */

static int fill(void) {
    unsigned char *dst;
    SceInt32 towrite, srcpos;
    if (sceMp3GetInfoToAddStreamData(h, &dst, &towrite, &srcpos) < 0) return -1;
    if (sceIoLseek32(fd, srcpos, PSP_SEEK_SET) < 0) return -1;
    int n = sceIoRead(fd, dst, towrite);
    if (n <= 0) return n;
    if (sceMp3NotifyAddStreamData(h, n) < 0) return -1;
    return n;
}

static void stop(void) {
    if (h >= 0) { sceMp3ReleaseMp3Handle(h); h = -1; }
    if (fd >= 0) { sceIoClose(fd); fd = -1; }
    playing = -1;
}

static int start(int i) {
    int r;
    stop();
    msg[0] = 0;
    fd = sceIoOpen(paths[i], PSP_O_RDONLY, 0777);
    if (fd < 0) { r = fd; fd = -1; snprintf(msg, sizeof(msg), "ERR abrir archivo: %08X", r); return -1; }
    int size = sceIoLseek32(fd, 0, PSP_SEEK_END);
    sceIoLseek32(fd, 0, PSP_SEEK_SET);
    /* saltar etiqueta ID3v2 si existe */
    int startpos = 0;
    unsigned char hd[10];
    if (sceIoRead(fd, hd, 10) == 10 && hd[0] == 'I' && hd[1] == 'D' && hd[2] == '3')
        startpos = 10 + ((hd[6] << 21) | (hd[7] << 14) | (hd[8] << 7) | hd[9]);
    sceIoLseek32(fd, 0, PSP_SEEK_SET);
    SceMp3InitArg a;
    memset(&a, 0, sizeof(a));
    a.mp3StreamStart = startpos;
    a.mp3StreamEnd = size;
    a.mp3Buf = mp3Buf;
    a.mp3BufSize = sizeof(mp3Buf);
    a.pcmBuf = (SceUChar8 *)pcmBuf;
    a.pcmBufSize = sizeof(pcmBuf);
    h = sceMp3ReserveMp3Handle(&a);
    if (h < 0) { r = h; h = -1; stop(); snprintf(msg, sizeof(msg), "ERR reservar mp3: %08X", r); return -1; }
    r = fill();
    if (r < 0) { stop(); snprintf(msg, sizeof(msg), "ERR leer datos: %08X", r); return -1; }
    r = sceMp3Init(h);
    if (r < 0) { stop(); snprintf(msg, sizeof(msg), "ERR iniciar mp3: %08X", r); return -1; }
    rate = sceMp3GetSamplingRate(h);
    int ms = sceMp3GetMaxOutputSample(h);
    if (src_ok && (src_rate != rate || src_samples != ms)) {
        sceAudioSRCChRelease();
        src_ok = 0;
        sceKernelDelayThread(50000);
    }
    if (!src_ok) {
        r = sceAudioSRCChReserve(ms, rate, 2);
        if (r < 0) { stop(); snprintf(msg, sizeof(msg), "ERR audio %dHz: %08X", rate, r); return -1; }
        src_ok = 1; src_rate = rate; src_samples = ms;
    }
    playing = i;
    paused = 0;
    snprintf(msg, sizeof(msg), "OK %d Hz", rate);
    return 0;
}

static void next(int d) {
    if (!count) return;
    int i = (playing >= 0 ? playing : sel) + d;
    if (i < 0) i = count - 1;
    if (i >= count) i = 0;
    sel = i;
    start(i);
}

/* una pasada de decodificacion; el audio bloqueante marca el ritmo */
static void pump(void) {
    if (playing < 0 || paused) { sceKernelDelayThread(16000); return; }
    if (sceMp3CheckStreamDataNeeded(h) > 0) fill();
    short *pcm;
    int bytes = sceMp3Decode(h, &pcm);
    if (bytes > 0) sceAudioSRCOutputBlocking(vol, pcm);
    else if (bytes < 0) { int e = bytes; stop(); snprintf(msg, sizeof(msg), "ERR decodificar: %08X", e); }
    else next(1); /* termino la pista: siguiente */
}

/* ---- pantalla ---- */
static void draw(void) {
    pspDebugScreenSetXY(0, 0);
    printf(" REPRODUCTOR PSP - Musica MP3\n");
    printf(" Carpeta: ms0:/MUSIC  (%d pistas)\n\n", count);
    int top = sel - 8;
    if (top < 0) top = 0;
    for (int i = 0; i < 17; i++) {
        int k = top + i;
        if (k < count) {
            const char *n = strrchr(paths[k], '/') + 1;
            printf(" %c%c %-60.60s\n", k == sel ? '>' : ' ', k == playing ? '*' : ' ', n);
        } else printf("%66s\n", "");
    }
    int sec = (playing >= 0) ? sceMp3GetSumDecodedSample(h) / rate : 0;
    printf("\n %s  %d:%02d   Vol %3d%%\n\n", playing < 0 ? "Detenido" : paused ? "Pausa   " : "Sonando ", sec / 60, sec % 60, vol * 100 / 0x8000);
    printf(" Arriba/Abajo: elegir   X: reproducir   O: pausa\n");
    printf(" L/R: anterior/siguiente   Izq/Der: volumen   HOME: salir\n");
    printf("\n %-64.64s\n", msg);
    if (!count) printf("\n Pon tus .mp3 en la carpeta MUSIC del memory stick.\n");
}

int main(void) {
    setup_callbacks();
    pspDebugScreenInit();
    int m1 = sceUtilityLoadModule(PSP_MODULE_AV_AVCODEC);
    int m2 = sceUtilityLoadModule(PSP_MODULE_AV_MP3);
    int m3 = sceMp3InitResource();
    snprintf(msg, sizeof(msg), "modulos: %08X %08X %08X", m1, m2, m3);
    sceCtrlSetSamplingCycle(0);
    sceCtrlSetSamplingMode(PSP_CTRL_MODE_ANALOG);
    scan("ms0:/MUSIC");
    scan("ms0:/PSP/MUSIC");

    SceCtrlData pad;
    unsigned int old = 0;
    int frame = 0;
    draw();
    for (;;) {
        sceCtrlPeekBufferPositive(&pad, 1);
        unsigned int dn = pad.Buttons & ~old;
        old = pad.Buttons;
        int ch_ui = 0;
        if ((dn & PSP_CTRL_UP) && sel > 0) { sel--; ch_ui = 1; }
        if ((dn & PSP_CTRL_DOWN) && sel < count - 1) { sel++; ch_ui = 1; }
        if ((dn & PSP_CTRL_CROSS) && count) { start(sel); ch_ui = 1; }
        if ((dn & PSP_CTRL_CIRCLE) && playing >= 0) { paused = !paused; ch_ui = 1; }
        if (dn & PSP_CTRL_RTRIGGER) { next(1); ch_ui = 1; }
        if (dn & PSP_CTRL_LTRIGGER) { next(-1); ch_ui = 1; }
        if ((dn & PSP_CTRL_RIGHT) && vol < 0x8000) { vol += 0x1000; if (vol > 0x8000) vol = 0x8000; ch_ui = 1; }
        if ((dn & PSP_CTRL_LEFT) && vol > 0) { vol -= 0x1000; if (vol < 0) vol = 0; ch_ui = 1; }
        pump();
        if (ch_ui || ++frame % 20 == 0) draw();
    }
    return 0;
}
