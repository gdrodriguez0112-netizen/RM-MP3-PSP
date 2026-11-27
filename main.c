#include <pspkernel.h>
#include <pspdebug.h>
#include <pspdisplay.h>
#include <pspctrl.h>
#include <pspaudio.h>
#include <pspmp3.h>
#include <psputility.h>
#include <pspiofilemgr.h>
#include <pspjpeg.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>

PSP_MODULE_INFO("Reproductor", 0, 1, 0);
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER);

#define MAXT 256
#define MAXV 128
#define W 480
#define H 272
#define STRIDE 512
#define RGB(r, g, b) (0xFF000000u | ((u32)(b) << 16) | ((u32)(g) << 8) | (u32)(r))

static char paths[MAXT + 1][256]; /* el ultimo es el audio del video en curso */
static char vpaths[MAXV][256];
static int count = 0, vcount = 0, vsel = 0, cat = 0;
static volatile int vmode = 0, stopreq = 0, ams = 0, jpeg_ok = 0;
static volatile int sel = 0, playing = -1, paused = 0, vol = 0x6000, run = 1;
static volatile int req = -1; /* pista pedida por la interfaz */
static volatile int sec = 0, prog = 0;
static volatile int lev[16];
static char msg[96] = "";

/* ---------------- salida con HOME ---------------- */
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

/* ---------------- listas de archivos ---------------- */
static void scan(const char *dir, const char *ext, char (*arr)[256], int *cnt, int max) {
    SceUID d = sceIoDopen(dir);
    if (d < 0) return;
    SceIoDirent e;
    memset(&e, 0, sizeof(e));
    while (sceIoDread(d, &e) > 0 && *cnt < max) {
        if (!FIO_S_ISDIR(e.d_stat.st_mode)) {
            int n = strlen(e.d_name);
            if (n > 4 && strcasecmp(e.d_name + n - 4, ext) == 0)
                snprintf(arr[(*cnt)++], 256, "%s/%s", dir, e.d_name);
        }
        memset(&e, 0, sizeof(e));
    }
    sceIoDclose(d);
}

/* ---------------- audio MP3 (hilo propio) ---------------- */
static unsigned char mp3Buf[16 * 1024] __attribute__((aligned(64)));
static short pcmBuf[16 * (1152 / 2)] __attribute__((aligned(64)));
static SceUID fd = -1;
static int h = -1, rate = 44100;
static int src_ok = 0, src_rate = 0, src_samples = 0; /* canal reservado una sola vez */
static int fsize = 0, sp0 = 0, lastpos = 0;

static int fill(void) {
    unsigned char *dst;
    SceInt32 towrite, srcpos;
    if (sceMp3GetInfoToAddStreamData(h, &dst, &towrite, &srcpos) < 0) return -1;
    if (sceIoLseek32(fd, srcpos, PSP_SEEK_SET) < 0) return -1;
    int n = sceIoRead(fd, dst, towrite);
    if (n <= 0) return n;
    if (sceMp3NotifyAddStreamData(h, n) < 0) return -1;
    lastpos = srcpos + n;
    return n;
}

static void stop(void) {
    if (h >= 0) { sceMp3ReleaseMp3Handle(h); h = -1; }
    if (fd >= 0) { sceIoClose(fd); fd = -1; }
    playing = -1;
    sec = 0;
    prog = 0;
}

static int start(int i) {
    int r;
    stop();
    msg[0] = 0;
    fd = sceIoOpen(paths[i], PSP_O_RDONLY, 0777);
    if (fd < 0) { r = fd; fd = -1; snprintf(msg, sizeof(msg), "ERR abrir archivo: %08X", r); return -1; }
    int size = sceIoLseek32(fd, 0, PSP_SEEK_END);
    sceIoLseek32(fd, 0, PSP_SEEK_SET);
    int startpos = 0;
    unsigned char hd[10];
    if (sceIoRead(fd, hd, 10) == 10 && hd[0] == 'I' && hd[1] == 'D' && hd[2] == '3')
        startpos = 10 + ((hd[6] << 21) | (hd[7] << 14) | (hd[8] << 7) | hd[9]);
    sceIoLseek32(fd, 0, PSP_SEEK_SET);
    fsize = size; sp0 = startpos; lastpos = startpos;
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

static void next_track(void) {
    if (!count) return;
    int i = (playing >= 0 ? playing : sel) + 1;
    if (i >= count) i = 0;
    sel = i;
    start(i);
}

static void levels(short *pcm, int bytes) {
    int fr = bytes / 4, per = fr / 16;
    if (per < 1) return;
    for (int k = 0; k < 16; k++) {
        int sum = 0;
        for (int j = 0; j < per; j++) sum += abs(pcm[(k * per + j) * 2]);
        int l = sum / per / 60;
        lev[k] = l > 100 ? 100 : l;
    }
}

static void pump(void) {
    if (playing < 0 || paused) { sceKernelDelayThread(16000); return; }
    if (sceMp3CheckStreamDataNeeded(h) > 0) fill();
    short *pcm;
    int bytes = sceMp3Decode(h, &pcm);
    if (bytes > 0) {
        levels(pcm, bytes);
        sec = sceMp3GetSumDecodedSample(h) / rate;
        ams = (int)((long long)sceMp3GetSumDecodedSample(h) * 1000 / rate);
        if (fsize > sp0) {
            int p = (int)((long long)(lastpos - sp0) * 1000 / (fsize - sp0));
            prog = p < 0 ? 0 : (p > 1000 ? 1000 : p);
        }
        sceAudioSRCOutputBlocking(vol, pcm);
    } else if (bytes < 0) {
        int e = bytes;
        stop();
        snprintf(msg, sizeof(msg), "ERR decodificar: %08X", e);
    } else if (vmode) stop();
    else next_track();
}

static int audio_thread(SceSize args, void *argp) {
    while (run) {
        if (stopreq) { stopreq = 0; stop(); }
        if (req >= 0) { int i = req; req = -1; start(i); }
        pump();
    }
    return 0;
}

/* ---------------- dibujo ---------------- */
static u32 back[STRIDE * H] __attribute__((aligned(64)));
static u32 bgbuf[STRIDE * H] __attribute__((aligned(64)));

static inline void px_blend(u32 *p, int r, int g, int b, int a) {
    u32 d = *p;
    int dr = d & 255, dg = (d >> 8) & 255, db = (d >> 16) & 255;
    dr += ((r - dr) * a) >> 8;
    dg += ((g - dg) * a) >> 8;
    db += ((b - db) * a) >> 8;
    *p = 0xFF000000u | ((u32)db << 16) | ((u32)dg << 8) | (u32)dr;
}

/* a: 0..256 (256 = solido) */
static void rect(int x, int y, int w, int hh, int r, int g, int b, int a) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { hh += y; y = 0; }
    if (x + w > W) w = W - x;
    if (y + hh > H) hh = H - y;
    if (w <= 0 || hh <= 0) return;
    for (int j = 0; j < hh; j++) {
        u32 *p = back + (y + j) * STRIDE + x;
        for (int i = 0; i < w; i++) px_blend(p + i, r, g, b, a);
    }
}

static void disc(int cx, int cy, int rad, int r, int g, int b, int a) {
    for (int y = -rad; y <= rad; y++) {
        int xs = (int)sqrtf((float)(rad * rad - y * y));
        rect(cx - xs, cy + y, 2 * xs + 1, 1, r, g, b, a);
    }
}

static void icon(int x, int y, int s, int kind, int active) {
    rect(x - 3, y - 3, s + 6, s + 6, 127, 214, 255, 40);
    for (int j = 0; j < s; j++) {
        int ins = (j < 3) ? 3 - j : (j >= s - 3 ? j - (s - 4) : 0);
        int t = j * 256 / s;
        rect(x + ins, y + j, s - 2 * ins, 1, 108 - 81 * t / 256, 195 - 100 * t / 256, 247 - 63 * t / 256, 256);
    }
    if (kind == 0) {
        disc(x + 14, y + 28, 5, 255, 255, 255, 256);
        disc(x + 28, y + 25, 5, 255, 255, 255, 256);
        rect(x + 17, y + 10, 2, 19, 255, 255, 255, 256);
        rect(x + 31, y + 7, 2, 19, 255, 255, 255, 256);
        rect(x + 17, y + 8, 16, 4, 255, 255, 255, 256);
    } else {
        for (int j = 0; j < 20; j++) {
            int w = (j < 10 ? j + 1 : 20 - j) * 16 / 10;
            rect(x + 14, y + 10 + j, w, 1, 255, 255, 255, 256);
        }
    }
    if (!active) rect(x - 3, y - 3, s + 6, s + 6, 4, 12, 32, 120);
}

static void build_bg(void) {
    for (int y = 0; y < H; y++) {
        int r = 11 - 7 * y / 271, g = 61 - 45 * y / 271, b = 145 - 104 * y / 271;
        for (int x = 0; x < STRIDE; x++) bgbuf[y * STRIDE + x] = RGB(r, g, b);
    }
}

static void waves(float t) {
    static int top[W];
    for (int j = 0; j < 4; j++) {
        int cr = 90 + j * 20, cg = 180 + j * 10, ca = (int)((0.10f + 0.03f * j) * 256);
        for (int x = 0; x < W; x++) {
            float yy = 150 + j * 22 + sinf(x / 70.0f + t / 1.8f + j * 1.3f) * (14 + j * 4) + sinf(x / 33.0f - t / 1.1f + j) * 5;
            int v = (int)yy;
            top[x] = v < 0 ? 0 : (v > H ? H : v);
        }
        for (int y = 120; y < H; y++) {
            u32 *row = back + y * STRIDE;
            for (int x = 0; x < W; x++)
                if (y >= top[x]) px_blend(row + x, cr, cg, 255, ca);
        }
    }
}

static void txt(int cx, int cy, int r, int g, int b) {
    pspDebugScreenSetTextColor(RGB(r, g, b));
    pspDebugScreenSetXY(cx, cy);
}

static void draw(float t) {
    static int bar[16];
    memcpy(back, bgbuf, sizeof(back));
    waves(t);
    rect(0, 0, W, 22, 2, 8, 24, 110);
    rect(0, 212, W, 60, 2, 8, 24, 150);

    /* visualizador reactivo al volumen del audio */
    for (int k = 0; k < 16; k++) {
        int tg = (playing >= 0 && !paused) ? lev[k] : 0;
        if (tg > bar[k]) bar[k] = tg; else bar[k] = bar[k] * 85 / 100;
        int hh = bar[k] * 90 / 100;
        rect(300 + k * 10, 202 - hh, 8, hh + 2, 127, 214, 255, 190);
        rect(300 + k * 10, 200 - hh, 8, 2, 230, 248, 255, 256);
    }

    icon(40, 22, 40, 0, cat == 0);
    icon(96, 22, 40, 1, cat == 1);

    /* ---- textos ---- */
    char (*lst)[256] = cat ? vpaths : paths;
    int n = cat ? vcount : count, sl = cat ? vsel : sel, pl = cat ? -1 : playing;
    txt(3, 1, 234, 246, 255);
    pspDebugScreenPrintf("REPRODUCTOR PSP");
    if (n) {
        txt(52, 1, 143, 180, 216);
        pspDebugScreenPrintf("%s %d/%d", cat ? "Video" : "Pista", (cat ? vsel : (playing >= 0 && playing < count ? playing : sel)) + 1, n);
    }
    txt(6, 8, cat ? 143 : 234, cat ? 180 : 246, cat ? 216 : 255);
    pspDebugScreenPrintf("Musica");
    txt(14, 8, cat ? 234 : 143, cat ? 246 : 180, cat ? 255 : 216);
    pspDebugScreenPrintf("Video");

    if (!n) {
        txt(6, 14, 234, 246, 255);
        pspDebugScreenPrintf("No hay %s.", cat ? "videos" : "canciones");
        txt(6, 16, 143, 180, 216);
        pspDebugScreenPrintf("%s", cat ? "Pon .avi MJPEG y .mp3 en la carpeta VIDEO" : "Copia tus MP3 a la carpeta MUSIC");
    }
    for (int d = -2; d <= 4; d++) {
        int k = sl + d;
        if (k < 0 || k >= n) continue;
        int row = 14 + 2 * d;
        if (d == 0) {
            rect(34, row * 8 - 4, 266, 16, 127, 214, 255, 70);
            rect(34, row * 8 - 4, 3, 16, 200, 240, 255, 200);
            txt(6, row, 255, 255, 255);
        } else if (d == 1 || d == -1) txt(6, row, 200, 225, 255);
        else if (d == 2 || d == -2) txt(6, row, 150, 180, 220);
        else txt(6, row, 110, 140, 190);
        pspDebugScreenPrintf("%c %-.36s", k == pl ? '*' : ' ', strrchr(lst[k], '/') + 1);
    }

    /* ---- estado, progreso, ayuda ---- */
    txt(4, 27, 234, 246, 255);
    int s = sec;
    pspDebugScreenPrintf("%s  %d:%02d", playing < 0 ? "Detenido" : (paused ? "Pausa   " : "Sonando "), s / 60, s % 60);
    txt(52, 27, 143, 180, 216);
    pspDebugScreenPrintf("Vol %3d%%", vol * 100 / 0x8000);
    rect(28, 233, 424, 4, 255, 255, 255, 60);
    rect(28, 233, 424 * prog / 1000, 4, 127, 214, 255, 230);
    txt(4, 31, 143, 180, 216);
    pspDebugScreenPrintf("X ok  O pausa  L/R pista  Tri/Cua vol  Izq/Der categoria");
    txt(4, 33, 110, 140, 190);
    pspDebugScreenPrintf("%-.60s", msg);
}

static void ui_next(int d) {
    if (!count) return;
    int i = (playing >= 0 ? playing : sel) + d;
    if (i < 0) i = count - 1;
    if (i >= count) i = 0;
    sel = i;
    req = i;
}

/* ---------------- video MJPEG (.avi) + audio .mp3 ---------------- */
static unsigned char jbuf[262144] __attribute__((aligned(64)));
static u32 vrgba[480 * 272] __attribute__((aligned(64)));
static unsigned char hdrbuf[65536];

/* lee el siguiente fotograma JPEG del AVI; devuelve su tamano o 0 si termino */
static int next_frame(SceUID f) {
    for (;;) {
        unsigned char c[8];
        if (sceIoRead(f, c, 8) != 8) return 0;
        int sz = c[4] | (c[5] << 8) | (c[6] << 16) | (c[7] << 24);
        if (sz < 0) return 0;
        if (!memcmp(c, "LIST", 4)) { sceIoLseek32(f, 4, PSP_SEEK_CUR); continue; }
        if (!memcmp(c, "idx1", 4)) return 0;
        int pad = sz & 1;
        if (c[2] == 'd' && c[3] == 'c' && sz <= (int)sizeof(jbuf)) {
            if (sceIoRead(f, jbuf, sz) != sz) return 0;
            if (pad) sceIoLseek32(f, 1, PSP_SEEK_CUR);
            return sz;
        }
        sceIoLseek32(f, sz + pad, PSP_SEEK_CUR);
    }
}

static void play_video(int vi) {
    if (!jpeg_ok) { snprintf(msg, sizeof(msg), "ERR jpeg no disponible: %08X", jpeg_ok); return; }
    SceUID vf = sceIoOpen(vpaths[vi], PSP_O_RDONLY, 0777);
    if (vf < 0) { snprintf(msg, sizeof(msg), "ERR abrir video: %08X", vf); return; }
    int hn = sceIoRead(vf, hdrbuf, sizeof(hdrbuf));
    int mv = -1;
    for (int i = 0; i + 4 <= hn; i++) if (!memcmp(hdrbuf + i, "movi", 4)) { mv = i + 4; break; }
    if (hn < 64 || mv < 0) { sceIoClose(vf); snprintf(msg, sizeof(msg), "ERR no es un AVI valido"); return; }
    int uspf = hdrbuf[32] | (hdrbuf[33] << 8) | (hdrbuf[34] << 16) | (hdrbuf[35] << 24);
    if (uspf < 10000 || uspf > 200000) uspf = 66667;
    sceIoLseek32(vf, mv, PSP_SEEK_SET);

    /* audio: mismo nombre pero .mp3 */
    char ap[256];
    snprintf(ap, sizeof(ap), "%s", vpaths[vi]);
    strcpy(ap + strlen(ap) - 4, ".mp3");
    int has_audio = 0;
    SceUID t = sceIoOpen(ap, PSP_O_RDONLY, 0777);
    if (t >= 0) { sceIoClose(t); has_audio = 1; }
    if (has_audio) {
        snprintf(paths[MAXT], 256, "%s", ap);
        vmode = 1;
        ams = 0;
        req = MAXT;
        for (int i = 0; i < 60 && playing < 0; i++) sceKernelDelayThread(50000);
        if (playing < 0) has_audio = 0;
    } else snprintf(msg, sizeof(msg), "Sin audio: falta %s", strrchr(ap, '/') + 1);

    memset((void *)0x44000000, 0, STRIDE * H * 4);
    SceCtrlData pad;
    sceCtrlPeekBufferPositive(&pad, 1);
    unsigned int old = pad.Buttons;
    long long t0 = sceKernelGetSystemTimeWide();
    int shown = -1, ended = 0;
    while (!ended) {
        sceCtrlPeekBufferPositive(&pad, 1);
        unsigned int dn = pad.Buttons & ~old;
        old = pad.Buttons;
        if (dn & PSP_CTRL_CROSS) break;
        if ((dn & PSP_CTRL_CIRCLE) && has_audio) paused = !paused;
        if ((dn & PSP_CTRL_TRIANGLE) && vol < 0x8000) { vol += 0x1000; if (vol > 0x8000) vol = 0x8000; }
        if ((dn & PSP_CTRL_SQUARE) && vol > 0) { vol -= 0x1000; if (vol < 0) vol = 0; }
        if (has_audio && playing < 0) break; /* termino el audio */
        long long now_ms = has_audio ? (long long)ams : (sceKernelGetSystemTimeWide() - t0) / 1000;
        int target = (int)(now_ms * 1000 / uspf);
        if (target > shown && !paused) {
            int got = 0;
            while (shown < target) {
                int sz = next_frame(vf);
                if (!sz) { ended = 1; break; }
                shown++;
                got = sz;
            }
            if (got && !ended) {
                int r = sceJpegDecodeMJpeg(jbuf, got, (u8 *)vrgba, 0);
                if (r > 0) {
                    int sw = (r >> 16) & 0xFFFF, sh = r & 0xFFFF;
                    int w = sw > 480 ? 480 : sw, hh = sh > 272 ? 272 : sh;
                    int ox = (480 - w) / 2, oy = (272 - hh) / 2;
                    for (int y = 0; y < hh; y++)
                        memcpy((u32 *)0x44000000 + (oy + y) * STRIDE + ox, vrgba + y * sw, w * 4);
                } else snprintf(msg, sizeof(msg), "ERR decodificar jpeg: %08X", r);
            }
        }
        sceDisplayWaitVblankStart();
    }
    sceIoClose(vf);
    stopreq = 1;
    vmode = 0;
    paused = 0;
    for (int i = 0; i < 20 && playing >= 0; i++) sceKernelDelayThread(25000);
}

int main(void) {
    setup_callbacks();
    pspDebugScreenInit();
    pspDebugScreenSetBase(back);
    pspDebugScreenEnableBackColor(0);
    int m1 = sceUtilityLoadModule(PSP_MODULE_AV_AVCODEC);
    int m2 = sceUtilityLoadModule(PSP_MODULE_AV_MP3);
    int m3 = sceMp3InitResource();
    snprintf(msg, sizeof(msg), "modulos: %08X %08X %08X", m1, m2, m3);
    sceCtrlSetSamplingCycle(0);
    sceCtrlSetSamplingMode(PSP_CTRL_MODE_ANALOG);
    build_bg();
    {
        int j1 = sceJpegInitMJpeg();
        int j2 = j1 >= 0 ? sceJpegCreateMJpeg(480, 272) : j1;
        jpeg_ok = (j1 >= 0 && j2 >= 0);
        if (!jpeg_ok) snprintf(msg, sizeof(msg), "jpeg: %08X %08X", j1, j2);
    }
    scan("ms0:/MUSIC", ".mp3", paths, &count, MAXT);
    scan("ms0:/PSP/MUSIC", ".mp3", paths, &count, MAXT);
    scan("ms0:/VIDEO", ".avi", vpaths, &vcount, MAXV);
    scan("ms0:/PSP/VIDEO", ".avi", vpaths, &vcount, MAXV);

    SceUID th = sceKernelCreateThread("audio", audio_thread, 0x12, 0x10000, PSP_THREAD_ATTR_USER, NULL);
    if (th >= 0) sceKernelStartThread(th, 0, NULL);

    SceCtrlData pad;
    unsigned int old = 0;
    for (;;) {
        sceCtrlPeekBufferPositive(&pad, 1);
        unsigned int dn = pad.Buttons & ~old;
        old = pad.Buttons;
        if (dn & PSP_CTRL_LEFT) cat = 0;
        if (dn & PSP_CTRL_RIGHT) cat = 1;
        if (cat == 0) {
            if ((dn & PSP_CTRL_UP) && sel > 0) sel--;
            if ((dn & PSP_CTRL_DOWN) && sel < count - 1) sel++;
            if ((dn & PSP_CTRL_CROSS) && count) req = sel;
            if ((dn & PSP_CTRL_CIRCLE) && playing >= 0) paused = !paused;
            if (dn & PSP_CTRL_RTRIGGER) ui_next(1);
            if (dn & PSP_CTRL_LTRIGGER) ui_next(-1);
        } else {
            if ((dn & PSP_CTRL_UP) && vsel > 0) vsel--;
            if ((dn & PSP_CTRL_DOWN) && vsel < vcount - 1) vsel++;
            if ((dn & PSP_CTRL_CROSS) && vcount) {
                play_video(vsel);
                sceCtrlPeekBufferPositive(&pad, 1);
                old = pad.Buttons;
            }
        }
        if ((dn & PSP_CTRL_TRIANGLE) && vol < 0x8000) { vol += 0x1000; if (vol > 0x8000) vol = 0x8000; }
        if ((dn & PSP_CTRL_SQUARE) && vol > 0) { vol -= 0x1000; if (vol < 0) vol = 0; }

        draw(sceKernelGetSystemTimeLow() / 1000000.0f);
        sceDisplayWaitVblankStart();
        memcpy((void *)0x44000000, back, sizeof(back));
        sceKernelDelayThread(20000);
    }
    return 0;
}
