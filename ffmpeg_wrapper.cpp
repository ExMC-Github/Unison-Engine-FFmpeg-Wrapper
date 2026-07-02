/**
 * ffmpeg.exe - FFmpeg Wrapper for video decoding (GPL)
 * 
 * This program runs as a separate process and uses FFmpeg (GPL) libraries
 * for video decoding. It communicates with the main engine via named pipes
 * and shared memory, avoiding GPL contamination of the main engine.
 * 
 * Output location: bin/ffmpeg/ffmpeg.exe
 * 
 * Communication Protocol:
 * - Commands via named pipe (text-based)
 * - Frame data via shared memory (binary)
 * 
 * Commands:
 *   LOAD <filepath>        - Load video file
 *   PLAY                   - Start/resume playback
 *   PAUSE                  - Pause playback
 *   STOP                   - Stop playback and reset
 *   SEEK <seconds>         - Seek to timestamp
 *   GET_FRAME              - Request current frame
 *   GET_INFO               - Get video info (width, height, duration)
 *   SET_LOOP <0|1>         - Enable/disable looping
 *   CLOSE                  - Close video and cleanup
 *   QUIT                   - Exit wrapper process
 * 
 * Responses:
 *   OK <message>           - Success
 *   ERROR <message>        - Error
 *   FRAME_READY <size>     - Frame data ready in shared memory
 *   INFO <w> <h> <dur>     - Video info response
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <timeapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <process.h>

// FFmpeg headers
extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
#include <libswresample/swresample.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
}

// Constants
#define CMD_PIPE_NAME "\\\\.\\pipe\\ffmpeg"
#define SHMEM_NAME "unison_ffmpeg_frame"
#define MAX_CMD_SIZE 4096
#define MAX_PATH_SIZE 2048

// Shared memory header layout
#define SHMEM_MAGIC 0x46464D50  // "FFMP"
struct ShmemHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t frameIndex;
    uint32_t frameSize;
    uint32_t width;
    uint32_t height;
    double   timestamp;
    // Frame data follows header (RGBA bytes)
};
#define SHMEM_HEADER_SIZE sizeof(ShmemHeader)
#define DEFAULT_SHMEM_SIZE (SHMEM_HEADER_SIZE + 1920 * 1080 * 4 * 2)

// Video state
static AVFormatContext* formatCtx = nullptr;
static AVCodecContext* videoCodecCtx = nullptr;
static AVCodecContext* audioCodecCtx = nullptr;
static AVFrame* frame = nullptr;
static AVFrame* frameRGB = nullptr;
static AVPacket* packet = nullptr;
static SwsContext* swsCtx = nullptr;
static SwrContext* swrCtx = nullptr;

// Audio playback (WASAPI)
static IMMDeviceEnumerator* audioDevEnum = nullptr;
static IMMDevice* audioDev = nullptr;
static IAudioClient* audioClient = nullptr;
static IAudioRenderClient* audioRender = nullptr;
static HANDLE audioEvent = nullptr;
static UINT32 audioBufferFrames = 0;
static BYTE* audioSilence = nullptr;
static bool audioInited = false;

static int videoStreamIndex = -1;
static int audioStreamIndex = -1;
static double duration = 0.0;
static double currentTime = 0.0;
static double videoTimeBase = 0.0;
static int videoWidth = 0;
static int videoHeight = 0;
static bool looping = false;
static bool playing = false;
static bool paused = false;
static bool loaded = false;

// Shared memory
static HANDLE hMapFile = nullptr;
static unsigned char* pSharedMem = nullptr;
static SIZE_T shmemSize = DEFAULT_SHMEM_SIZE;

// Pipes
static HANDLE hCmdPipe = nullptr;
static HANDLE hDataPipe = nullptr;

// Frame buffer
static unsigned char* frameBuffer = nullptr;
static int frameBufferSize = 0;

// Thread for playback
static HANDLE hPlayThread = nullptr;
static volatile bool stopPlayThread = false;

// ============================================================================
// Utility Functions
// ============================================================================

static void send_response(const char* response) {
    if (hCmdPipe) {
        DWORD written;
        WriteFile(hCmdPipe, response, (DWORD)strlen(response), &written, nullptr);
        FlushFileBuffers(hCmdPipe);
    }
}

static void send_ok(const char* msg) {
    char buf[512];
    snprintf(buf, sizeof(buf), "OK %s\n", msg);
    send_response(buf);
}

static void send_error(const char* msg) {
    char buf[512];
    snprintf(buf, sizeof(buf), "ERROR %s\n", msg);
    send_response(buf);
}

static void send_info() {
    char buf[256];
    snprintf(buf, sizeof(buf), "INFO %d %d %.3f\n", videoWidth, videoHeight, duration);
    send_response(buf);
}

// Forward declarations
static bool init_wasapi_audio(int sampleRate, int channels, AVSampleFormat fmt);
static void write_audio_data(unsigned char* data, int size);
static void cleanup_audio();

// ============================================================================
// Video Functions
// ============================================================================

static bool init_shared_memory() {
    if (pSharedMem) return true;
    
    hMapFile = CreateFileMappingA(
        INVALID_HANDLE_VALUE,
        nullptr,
        PAGE_READWRITE,
        0,
        (DWORD)shmemSize,
        SHMEM_NAME
    );
    
    if (!hMapFile) {
        return false;
    }
    
    pSharedMem = (unsigned char*)MapViewOfFile(
        hMapFile,
        FILE_MAP_ALL_ACCESS,
        0, 0,
        shmemSize
    );
    
    if (!pSharedMem) {
        CloseHandle(hMapFile);
        hMapFile = nullptr;
        return false;
    }
    
    // Initialize header
    ShmemHeader* hdr = (ShmemHeader*)pSharedMem;
    ZeroMemory(hdr, SHMEM_HEADER_SIZE);
    hdr->magic = SHMEM_MAGIC;
    hdr->version = 1;
    
    return true;
}

static void cleanup_shared_memory() {
    if (pSharedMem) {
        UnmapViewOfFile(pSharedMem);
        pSharedMem = nullptr;
    }
    if (hMapFile) {
        CloseHandle(hMapFile);
        hMapFile = nullptr;
    }
}

static bool load_video(const char* filepath) {
    // Cleanup previous
    if (loaded) {
        if (swsCtx) sws_freeContext(swsCtx);
        if (frameBuffer) delete[] frameBuffer;
        if (frameRGB) av_frame_free(&frameRGB);
        if (frame) av_frame_free(&frame);
        if (packet) av_packet_free(&packet);
        if (videoCodecCtx) avcodec_free_context(&videoCodecCtx);
        if (audioCodecCtx) avcodec_free_context(&audioCodecCtx);
        if (formatCtx) avformat_close_input(&formatCtx);
        
        swsCtx = nullptr;
        frameBuffer = nullptr;
        frameRGB = nullptr;
        frame = nullptr;
        packet = nullptr;
        videoCodecCtx = nullptr;
        audioCodecCtx = nullptr;
        formatCtx = nullptr;
        videoStreamIndex = -1;
        audioStreamIndex = -1;
        loaded = false;
    }
    
    formatCtx = avformat_alloc_context();
    if (avformat_open_input(&formatCtx, filepath, nullptr, nullptr) != 0) {
        send_error("Failed to open video file");
        return false;
    }
    
    if (avformat_find_stream_info(formatCtx, nullptr) < 0) {
        avformat_close_input(&formatCtx);
        send_error("Failed to find stream info");
        return false;
    }
    
    // Find streams
    for (unsigned int i = 0; i < formatCtx->nb_streams; i++) {
        if (formatCtx->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && videoStreamIndex == -1) {
            videoStreamIndex = i;
        }
        if (formatCtx->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && audioStreamIndex == -1) {
            audioStreamIndex = i;
        }
    }
    
    if (videoStreamIndex == -1) {
        avformat_close_input(&formatCtx);
        send_error("No video stream found");
        return false;
    }
    
    // Video codec
    AVCodecParameters* codecPar = formatCtx->streams[videoStreamIndex]->codecpar;
    const AVCodec* codec = avcodec_find_decoder(codecPar->codec_id);
    if (!codec) {
        avformat_close_input(&formatCtx);
        send_error("Video decoder not found");
        return false;
    }
    
    videoCodecCtx = avcodec_alloc_context3(codec);
    if (avcodec_parameters_to_context(videoCodecCtx, codecPar) < 0) {
        avcodec_free_context(&videoCodecCtx);
        avformat_close_input(&formatCtx);
        send_error("Failed to copy codec params");
        return false;
    }
    
    if (avcodec_open2(videoCodecCtx, codec, nullptr) < 0) {
        avcodec_free_context(&videoCodecCtx);
        avformat_close_input(&formatCtx);
        send_error("Failed to open video codec");
        return false;
    }
    
    // Audio codec (if available)
    if (audioStreamIndex >= 0) {
        AVCodecParameters* audioPar = formatCtx->streams[audioStreamIndex]->codecpar;
        const AVCodec* audioCodec = avcodec_find_decoder(audioPar->codec_id);
        if (audioCodec) {
            audioCodecCtx = avcodec_alloc_context3(audioCodec);
            avcodec_parameters_to_context(audioCodecCtx, audioPar);
            avcodec_open2(audioCodecCtx, audioCodec, nullptr);
            init_wasapi_audio(audioCodecCtx->sample_rate, 
                audioCodecCtx->ch_layout.nb_channels > 0 ? audioCodecCtx->ch_layout.nb_channels : 2,
                audioCodecCtx->sample_fmt);
        }
    }
    
    videoWidth = videoCodecCtx->width;
    videoHeight = videoCodecCtx->height;
    videoTimeBase = av_q2d(formatCtx->streams[videoStreamIndex]->time_base);
    duration = (double)formatCtx->duration / AV_TIME_BASE;
    
    // Allocate frames
    frame = av_frame_alloc();
    frameRGB = av_frame_alloc();
    packet = av_packet_alloc();
    
    // Frame buffer (RGBA)
    frameBufferSize = av_image_get_buffer_size(AV_PIX_FMT_RGBA, videoWidth, videoHeight, 1);
    frameBuffer = new unsigned char[frameBufferSize];
    
    av_image_fill_arrays(frameRGB->data, frameRGB->linesize, frameBuffer,
        AV_PIX_FMT_RGBA, videoWidth, videoHeight, 1);
    
    // Sws context for conversion
    swsCtx = sws_getContext(
        videoWidth, videoHeight, videoCodecCtx->pix_fmt,
        videoWidth, videoHeight, AV_PIX_FMT_RGBA,
        SWS_BILINEAR, nullptr, nullptr, nullptr
    );
    
    // Ensure shared memory is large enough
    SIZE_T neededSize = (SIZE_T)frameBufferSize + 64;  // +64 for header
    if (neededSize > shmemSize) {
        cleanup_shared_memory();
        shmemSize = neededSize;
        if (!init_shared_memory()) {
            send_error("Failed to resize shared memory");
            return false;
        }
    }
    
    loaded = true;
    currentTime = 0.0;
    
    send_ok("Video loaded");
    return true;
}

// ============================================================================
// WASAPI Audio
// ============================================================================

static bool init_wasapi_audio(int sampleRate, int channels, AVSampleFormat fmt) {
    if (audioInited) return true;
    
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    
    HRESULT hr = CoCreateInstance(
        __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
        __uuidof(IMMDeviceEnumerator), (void**)&audioDevEnum);
    if (FAILED(hr)) return false;
    
    hr = audioDevEnum->GetDefaultAudioEndpoint(eRender, eConsole, &audioDev);
    if (FAILED(hr)) return false;
    
    hr = audioDev->Activate(__uuidof(IAudioClient), CLSCTX_ALL,
        nullptr, (void**)&audioClient);
    if (FAILED(hr)) return false;
    
    WAVEFORMATEX wfx = {0};
    wfx.wFormatTag = WAVE_FORMAT_PCM;
    wfx.nChannels = channels;
    wfx.nSamplesPerSec = sampleRate;
    wfx.wBitsPerSample = 16;
    wfx.nBlockAlign = channels * 2;
    wfx.nAvgBytesPerSec = sampleRate * channels * 2;
    wfx.cbSize = 0;
    
    REFERENCE_TIME hnsBufDuration = 10000000; // 1 second buffer
    hr = audioClient->Initialize(AUDCLNT_SHAREMODE_SHARED,
        AUDCLNT_STREAMFLAGS_EVENTCALLBACK, hnsBufDuration, 0, &wfx, nullptr);
    if (FAILED(hr)) return false;
    
    hr = audioClient->GetBufferSize(&audioBufferFrames);
    if (FAILED(hr)) return false;
    
    hr = audioClient->GetService(__uuidof(IAudioRenderClient), (void**)&audioRender);
    if (FAILED(hr)) return false;
    
    audioEvent = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    hr = audioClient->SetEventHandle(audioEvent);
    if (FAILED(hr)) return false;
    
    // Fill initial silence
    BYTE* data;
    hr = audioRender->GetBuffer(audioBufferFrames, &data);
    if (SUCCEEDED(hr)) {
        memset(data, 0, audioBufferFrames * wfx.nBlockAlign);
        audioRender->ReleaseBuffer(audioBufferFrames, AUDCLNT_BUFFERFLAGS_SILENT);
    }
    
    audioClient->Start();
    
    audioInited = true;
    return true;
}

static void write_audio_data(unsigned char* data, int size) {
    if (!audioInited || !audioRender || size <= 0) return;
    
    WaitForSingleObject(audioEvent, 100);
    
    UINT32 padding;
    audioClient->GetCurrentPadding(&padding);
    UINT32 avail = audioBufferFrames - padding;
    
    // Each frame = 2 channels * 2 bytes = 4 bytes
    int sampleSize = 4; // stereo 16-bit
    UINT32 framesToWrite = size / sampleSize;
    if (framesToWrite > avail) framesToWrite = avail;
    if (framesToWrite == 0) return;
    
    int bytesToWrite = framesToWrite * sampleSize;
    
    BYTE* buf;
    HRESULT hr = audioRender->GetBuffer(framesToWrite, &buf);
    if (SUCCEEDED(hr)) {
        memcpy(buf, data, bytesToWrite);
        audioRender->ReleaseBuffer(framesToWrite, 0);
    }
}

static void cleanup_audio() {
    if (audioClient) {
        audioClient->Stop();
        audioClient->Release();
        audioClient = nullptr;
    }
    if (audioRender) { audioRender->Release(); audioRender = nullptr; }
    if (audioDev) { audioDev->Release(); audioDev = nullptr; }
    if (audioDevEnum) { audioDevEnum->Release(); audioDevEnum = nullptr; }
    if (audioEvent) { CloseHandle(audioEvent); audioEvent = nullptr; }
    if (swrCtx) { swr_free(&swrCtx); swrCtx = nullptr; }
    audioInited = false;
}

static bool decode_frame() {
    if (!loaded) return false;
    
    int ret = av_read_frame(formatCtx, packet);
    if (ret < 0) {
        if (looping) {
            av_seek_frame(formatCtx, videoStreamIndex, 0, AVSEEK_FLAG_BACKWARD);
            avcodec_flush_buffers(videoCodecCtx);
            if (audioCodecCtx) avcodec_flush_buffers(audioCodecCtx);
            currentTime = 0.0;
            return decode_frame();
        }
        playing = false;
        return false;
    }
    
    // Handle audio packets
    if (packet->stream_index == audioStreamIndex && audioCodecCtx && audioInited) {
        avcodec_send_packet(audioCodecCtx, packet);
        AVFrame* aframe = av_frame_alloc();
        while (avcodec_receive_frame(audioCodecCtx, aframe) >= 0) {
            // Resample to stereo 16-bit if needed
            if (!swrCtx) {
                SwrContext* ctx;
                swr_alloc_set_opts2(&ctx,
                    &audioCodecCtx->ch_layout, AV_SAMPLE_FMT_S16, audioCodecCtx->sample_rate,
                    &audioCodecCtx->ch_layout, audioCodecCtx->sample_fmt, audioCodecCtx->sample_rate,
                    0, nullptr);
                if (ctx) {
                    swr_init(ctx);
                    swrCtx = ctx;
                }
            }
            if (swrCtx) {
                int outSamples = swr_get_out_samples(swrCtx, aframe->nb_samples);
                int outBufSize = outSamples * 4; // stereo 16-bit
                unsigned char* outBuf = (unsigned char*)malloc(outBufSize);
                int converted = swr_convert(swrCtx, &outBuf, outSamples,
                    (const uint8_t**)aframe->data, aframe->nb_samples);
                if (converted > 0) {
                    write_audio_data(outBuf, converted * 4);
                }
                free(outBuf);
            }
        }
        av_frame_free(&aframe);
        av_packet_unref(packet);
        return decode_frame(); // keep looking for video frame
    }
    
    // Not a video packet? Skip
    if (packet->stream_index != videoStreamIndex) {
        av_packet_unref(packet);
        return decode_frame();
    }
    
    ret = avcodec_send_packet(videoCodecCtx, packet);
    if (ret < 0) {
        av_packet_unref(packet);
        return false;
    }
    
    ret = avcodec_receive_frame(videoCodecCtx, frame);
    if (ret == 0) {
        sws_scale(swsCtx, frame->data, frame->linesize, 0,
            videoHeight, frameRGB->data, frameRGB->linesize);
        currentTime = frame->pts * videoTimeBase;
        av_packet_unref(packet);
        return true;
    }
    
    av_packet_unref(packet);
    return false;
}

static bool get_frame() {
    if (!loaded) {
        send_error("No video loaded");
        return false;
    }
    
    if (!decode_frame()) {
        send_error("Failed to decode frame");
        return false;
    }
    
    // Copy frame to shared memory with header
    if (pSharedMem && frameBuffer) {
        ShmemHeader* hdr = (ShmemHeader*)pSharedMem;
        hdr->frameSize = frameBufferSize;
        hdr->width = videoWidth;
        hdr->height = videoHeight;
        hdr->timestamp = currentTime;
        hdr->frameIndex++;
        
        memcpy(pSharedMem + SHMEM_HEADER_SIZE, frameBuffer, frameBufferSize);
        return true;
    }
    
    send_error("Shared memory not initialized");
    return false;
}

static void seek_video(double seconds) {
    if (!loaded) {
        send_error("No video loaded");
        return;
    }
    
    int64_t timestamp = (int64_t)(seconds / videoTimeBase);
    if (av_seek_frame(formatCtx, videoStreamIndex, timestamp, AVSEEK_FLAG_BACKWARD) >= 0) {
        avcodec_flush_buffers(videoCodecCtx);
        currentTime = seconds;
        send_ok("Seek complete");
    } else {
        send_error("Seek failed");
    }
}

static void close_video() {
    stopPlayThread = true;
    if (hPlayThread) {
        WaitForSingleObject(hPlayThread, 1000);
        CloseHandle(hPlayThread);
        hPlayThread = nullptr;
    }
    
    cleanup_audio();
    
    if (swsCtx) sws_freeContext(swsCtx);
    if (frameBuffer) delete[] frameBuffer;
    if (frameRGB) av_frame_free(&frameRGB);
    if (frame) av_frame_free(&frame);
    if (packet) av_packet_free(&packet);
    if (videoCodecCtx) avcodec_free_context(&videoCodecCtx);
    if (audioCodecCtx) avcodec_free_context(&audioCodecCtx);
    if (formatCtx) avformat_close_input(&formatCtx);
    
    swsCtx = nullptr;
    frameBuffer = nullptr;
    frameRGB = nullptr;
    frame = nullptr;
    packet = nullptr;
    videoCodecCtx = nullptr;
    audioCodecCtx = nullptr;
    formatCtx = nullptr;
    videoStreamIndex = -1;
    audioStreamIndex = -1;
    videoWidth = 0;
    videoHeight = 0;
    duration = 0.0;
    currentTime = 0.0;
    loaded = false;
    playing = false;
    paused = false;
    
    send_ok("Video closed");
}

// ============================================================================
// Playback Thread
// ============================================================================

static unsigned __stdcall playback_thread(void* arg) {
    timeBeginPeriod(1); // Set timer resolution to 1ms
    
    double frameRate = av_q2d(formatCtx->streams[videoStreamIndex]->r_frame_rate);
    if (frameRate <= 0.0) frameRate = 30.0;
    double frameInterval = 1000.0 / frameRate; // ms
    
    LARGE_INTEGER freq, last, now;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&last);
    
    while (!stopPlayThread && playing) {
        if (paused) {
            Sleep(10);
            QueryPerformanceCounter(&last);
            continue;
        }
        
        QueryPerformanceCounter(&now);
        double elapsedMs = (double)(now.QuadPart - last.QuadPart) * 1000.0 / (double)freq.QuadPart;
        
        if (elapsedMs < frameInterval) {
            DWORD waitMs = (DWORD)(frameInterval - elapsedMs);
            if (waitMs > 20) waitMs = 20;
            if (waitMs < 1) waitMs = 1;
            Sleep(waitMs);
            continue;
        }
        
        last = now;
        
        if (decode_frame()) {
            ShmemHeader* hdr = (ShmemHeader*)pSharedMem;
            hdr->frameSize = frameBufferSize;
            hdr->width = videoWidth;
            hdr->height = videoHeight;
            hdr->timestamp = currentTime;
            InterlockedIncrement(&hdr->frameIndex);
            memcpy(pSharedMem + SHMEM_HEADER_SIZE, frameBuffer, frameBufferSize);
        } else {
            if (!looping) {
                playing = false;
                break;
            }
        }
    }
    
    timeEndPeriod(1);
    return 0;
}

static void start_playback() {
    if (!loaded) {
        send_error("No video loaded");
        return;
    }
    
    if (playing && !paused) {
        send_ok("Already playing");
        return;
    }
    
    if (paused) {
        paused = false;
        send_ok("Playback resumed");
        return;
    }
    
    playing = true;
    paused = false;
    stopPlayThread = false;
    
    hPlayThread = (HANDLE)_beginthreadex(nullptr, 0, playback_thread, nullptr, 0, nullptr);
    if (hPlayThread) {
        send_ok("Playback started");
    } else {
        playing = false;
        send_error("Failed to start playback thread");
    }
}

static void pause_playback() {
    if (!loaded || !playing) {
        send_error("Not playing");
        return;
    }
    
    paused = true;
    send_ok("Playback paused");
}

static void stop_playback() {
    stopPlayThread = true;
    if (hPlayThread) {
        WaitForSingleObject(hPlayThread, 1000);
        CloseHandle(hPlayThread);
        hPlayThread = nullptr;
    }
    
    playing = false;
    paused = false;
    
    if (loaded && formatCtx) {
        av_seek_frame(formatCtx, videoStreamIndex, 0, AVSEEK_FLAG_BACKWARD);
        avcodec_flush_buffers(videoCodecCtx);
        currentTime = 0.0;
    }
    
    send_ok("Playback stopped");
}

// ============================================================================
// Command Processing
// ============================================================================

static void process_command(const char* cmd) {
    // Parse command
    char command[64] = {0};
    char arg[MAX_PATH_SIZE] = {0};
    
    const char* space = strchr(cmd, ' ');
    if (space) {
        strncpy(command, cmd, space - cmd);
        strncpy(arg, space + 1, MAX_PATH_SIZE - 1);
        // Trim newline from arg
        char* newline = strchr(arg, '\n');
        if (newline) *newline = '\0';
    } else {
        strncpy(command, cmd, 63);
        char* newline = strchr(command, '\n');
        if (newline) *newline = '\0';
    }
    
    // Process
    if (strcmp(command, "LOAD") == 0) {
        load_video(arg);
    }
    else if (strcmp(command, "PLAY") == 0) {
        start_playback();
    }
    else if (strcmp(command, "PAUSE") == 0) {
        pause_playback();
    }
    else if (strcmp(command, "STOP") == 0) {
        stop_playback();
    }
    else if (strcmp(command, "SEEK") == 0) {
        double seconds = atof(arg);
        seek_video(seconds);
    }
    else if (strcmp(command, "GET_INFO") == 0) {
        if (loaded) {
            send_info();
        } else {
            send_error("No video loaded");
        }
    }
    else if (strcmp(command, "SET_LOOP") == 0) {
        looping = (atoi(arg) != 0);
        send_ok(looping ? "Loop enabled" : "Loop disabled");
    }
    else if (strcmp(command, "CLOSE") == 0) {
        close_video();
    }
    else if (strcmp(command, "QUIT") == 0) {
        close_video();
        cleanup_shared_memory();
        send_ok("Goodbye");
        ExitProcess(0);
    }
    else if (strcmp(command, "PING") == 0) {
        send_ok("Pong");
    }
    else {
        send_error("Unknown command");
    }
}

// ============================================================================
// IPC Setup
// ============================================================================

static bool create_pipes() {
    // Build pipe name at runtime to avoid compile-time escape issues
    char pipeName[256];
    snprintf(pipeName, sizeof(pipeName), "\\\\.\\pipe\\ffmpeg");
    
    hCmdPipe = CreateNamedPipeA(
        pipeName,
        PIPE_ACCESS_DUPLEX,
        PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT,
        1,
        MAX_CMD_SIZE, MAX_CMD_SIZE,
        0, nullptr
    );
    
    if (hCmdPipe == INVALID_HANDLE_VALUE) {
        return false;
    }
    
    return true;
}

static bool wait_for_client() {
    if (ConnectNamedPipe(hCmdPipe, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED) {
        return true;
    }
    return false;
}

// ============================================================================
// Main Entry Point
// ============================================================================

int main(int argc, char* argv[]) {
    // Initialize shared memory
    if (!init_shared_memory()) {
        return 1;
    }
    
    // Create pipes
    if (!create_pipes()) {
        cleanup_shared_memory();
        return 1;
    }
    
    // Wait for client (main engine)
    if (!wait_for_client()) {
        CloseHandle(hCmdPipe);
        cleanup_shared_memory();
        return 1;
    }
    
    // Main loop: receive and process commands
    char cmdBuffer[MAX_CMD_SIZE];
    DWORD bytesRead;
    
    while (true) {
        if (ReadFile(hCmdPipe, cmdBuffer, MAX_CMD_SIZE - 1, &bytesRead, nullptr)) {
            if (bytesRead > 0) {
                cmdBuffer[bytesRead] = '\0';
                process_command(cmdBuffer);
            }
        } else {
            break;
        }
    }
    
    // Cleanup
    close_video();
    CloseHandle(hCmdPipe);
    cleanup_shared_memory();
    
    return 0;
}
