#include <pspkernel.h>
#include <pspdebug.h>
#include <pspctrl.h>
#include <SDL/SDL.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>

PSP_MODULE_INFO("M17_VideoPlayer", 0, 1, 1);
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER | THREAD_ATTR_VFPU);

#define SCREEN_WIDTH 480
#define SCREEN_HEIGHT 272

int exit_callback(int arg1, int arg2, void *common) {
    sceKernelExitGame();
    return 0;
}

int CallbackThread(SceSize args, void *argp) {
    int cbid = sceKernelCreateCallback("Exit Callback", exit_callback, NULL);
    sceKernelRegisterExitCallback(cbid);
    sceKernelSleepThreadCB();
    return 0;
}

int SetupCallbacks(void) {
    int thid = sceKernelCreateThread("update_thread", CallbackThread, 0x11, 0xFA0, 0, 0);
    if (thid >= 0) sceKernelStartThread(thid, 0, 0);
    return thid;
}

int main(int argc, char *argv[]) {
    SetupCallbacks();
    
    SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO);
    SDL_Surface *screen = SDL_SetVideoMode(SCREEN_WIDTH, SCREEN_HEIGHT, 16, SDL_SWSURFACE);
    
    av_register_all();
    AVFormatContext *pFormatCtx = NULL;
    
    const char *filepath = "ms0:/VIDEO/video.mp4";
    
    if (avformat_open_input(&pFormatCtx, filepath, NULL, NULL) != 0) {
        return -1; 
    }
    
    avformat_find_stream_info(pFormatCtx, NULL);
    
    int videoStream = -1;
    for (int i = 0; i < pFormatCtx->nb_streams; i++) {
        if (pFormatCtx->streams[i]->codec->codec_type == AVMEDIA_TYPE_VIDEO) {
            videoStream = i;
            break;
        }
    }
    
    if (videoStream == -1) return -1;

    AVCodecContext *pCodecCtx = pFormatCtx->streams[videoStream]->codec;
    AVCodec *pCodec = avcodec_find_decoder(pCodecCtx->codec_id);
    avcodec_open2(pCodecCtx, pCodec, NULL);
    
    AVFrame *pFrame = av_frame_alloc();
    AVPacket packet;
    SDL_Overlay *bmp = SDL_CreateYUVOverlay(pCodecCtx->width, pCodecCtx->height, SDL_YV12_OVERLAY, screen);
    
    struct SwsContext *sws_ctx = sws_getContext(
        pCodecCtx->width, pCodecCtx->height, pCodecCtx->pix_fmt,
        SCREEN_WIDTH, SCREEN_HEIGHT, AV_PIX_FMT_YUV420P,
        SWS_BILINEAR, NULL, NULL, NULL
    );

    SceCtrlData pad;
    int paused = 0;

    while (1) {
        sceCtrlReadBufferPositive(&pad, 1);
        
        if (pad.Buttons & PSP_CTRL_START) break; 
        if (pad.Buttons & PSP_CTRL_CROSS) {      
            paused = !paused;
            sceKernelDelayThread(200000);
        }

        if (!paused && av_read_frame(pFormatCtx, &packet) >= 0) {
            if (packet.stream_index == videoStream) {
                int frameFinished;
                avcodec_decode_video2(pCodecCtx, pFrame, &frameFinished, &packet);
                
                if (frameFinished) {
                    SDL_LockYUVOverlay(bmp);
                    AVPicture pict;
                    pict.data[0] = bmp->pixels[0];
                    pict.data[1] = bmp->pixels[2];
                    pict.data[2] = bmp->pixels[1];
                    pict.linesize[0] = bmp->pitches[0];
                    pict.linesize[1] = bmp->pitches[2];
                    pict.linesize[2] = bmp->pitches[1];
                    
                    sws_scale(sws_ctx, (uint8_t const * const *)pFrame->data,
                              pFrame->linesize, 0, pCodecCtx->height,
                              pict.data, pict.linesize);
                    
                    SDL_UnlockYUVOverlay(bmp);
                    SDL_Rect rect = {0, 0, SCREEN_WIDTH, SCREEN_HEIGHT};
                    SDL_DisplayYUVOverlay(bmp, &rect);
                }
            }
            av_free_packet(&packet);
        }
    }

    av_free(pFrame);
    avcodec_close(pCodecCtx);
    avformat_close_input(&pFormatCtx);
    SDL_Quit();
    sceKernelExitGame();
    return 0;
}
