/* Copyright (C) 2026 heydemoura */
#include "avcap.h"
#include "log.h"
#include <dlfcn.h>
#include <limits.h>
#include <stdatomic.h>
#include <string.h>
#include <unistd.h>

#define AVCAP_INVALID ((int)0x81950001)
#define AVCAP_EMPTY ((int)0x81950002)
#define AVCAP_OVERRUN ((int)0x81950004)

static void *g_lib, *g_ipmi, *g_video;
static int g_initialized, g_err;
static int (*p_Initialize)(void), (*p_Terminate)(void);
static int (*p_OpenVideo)(void **, void *, int);
static int (*p_Start)(void *), (*p_Stop)(void *), (*p_Close)(void *);
static int (*p_ReadVideo)(void *, void *, uint64_t, void *, int);
static int (*p_GetVideoOutMode)(int *);
static int (*p_GetHeaders)(void *, void *);
static int (*p_RequestKeyFrame)(void *);
static void *g_kernel;
static uint64_t (*p_ReadTsc)(void);
static uint64_t g_tsc_frequency, g_source_origin, g_target_origin;
static int g_clock_set;
static void *g_ra_lib;
static int (*p_RaSet)(int, void (*)(int,int,void *), void *);
static int (*p_RaCheck)(int, const char *);
static int (*p_RaState)(int, const char *, void *, int);
static int (*p_RaClear)(int);
static int g_ra_registered, g_ra_owned;
static atomic_int g_ra_event, g_ra_resource, g_ra_wait_running;
static uint8_t g_headers[264];
static size_t g_headers_len;
static uint64_t g_keyframe_clock_us;
static int g_have_keyframe_clock;
#define KEYFRAME_INTERVAL_US UINT64_C(2000000)
#define VIDEO_RESOURCE 0xb4
#define VIDEO_RESOURCE_4K 0xb6
#define AVCAP_LAYOUT_SHIFT 8

static void resource_callback(int id, int event, void *info) {
  if (id != atomic_load(&g_ra_resource) || event != 1 || !info) return;
  /* The completion includes up to five 32-byte state names. Match both the
   * resource and requested state so a late RUNNING cannot finish a STOP wait. */
  const uint8_t *result = info;
  uint32_t count;
  memcpy(&count, result + 4, sizeof(count));
  if (count > 5) return;
  const char *expected = atomic_load(&g_ra_wait_running) ? "RUNNING" : "STOP";
  for (uint32_t i=0; i<count; ++i) {
    if (!strncmp((const char *)result + 0x18 + i*0x20, expected, 0x20)) {
      atomic_store(&g_ra_event, *result == 1 ? 1 : -1);
      return;
    }
  }
}
static int resource_wait(void) {
  /* A 4K allocation can renegotiate other media resources. On the console it
   * takes longer than the one-second wait sufficient for the smaller tap. */
  for (unsigned i=0; i<3000; ++i) {
    int event = atomic_load(&g_ra_event);
    if (event) return event > 0 ? 0 : (int)0x81950008;
    usleep(5000);
  }
  return (int)0x81950008;
}
static void resource_release(void) {
  if (g_ra_owned) {
    atomic_store(&g_ra_wait_running, 0);
    atomic_store(&g_ra_event, 0);
    int resource = atomic_load(&g_ra_resource);
    int r = p_RaState(resource, "STOP", NULL, getpid());
    if (r >= 0) r = resource_wait();
    LOG("avcap: ResourceArbitrator 0x%x STOP -> 0x%x", resource, r);
    if (r >= 0) g_ra_owned = 0;
  }
}
static int resource_acquire(int resource) {
  /* Do not replace an allocation whose release has not completed. */
  if (g_ra_owned) {
    resource_release();
    if (g_ra_owned) return (int)0x81950008;
  }
  if (!g_ra_lib) {
    g_ra_lib = dlopen("libSceResourceArbitrator.sprx", RTLD_NOW | RTLD_GLOBAL);
    if (!g_ra_lib) return -1;
    p_RaSet = dlsym(g_ra_lib, "sceResourceArbitratorSetCallback");
    p_RaCheck = dlsym(g_ra_lib, "sceResourceArbitratorIsExecutable");
    p_RaState = dlsym(g_ra_lib, "sceResourceArbitratorChangeState");
    p_RaClear = dlsym(g_ra_lib, "sceResourceArbitratorClearCallback");
  }
  if (!p_RaSet || !p_RaCheck || !p_RaState || !p_RaClear) return -1;
  atomic_store(&g_ra_resource, resource);
  int registered_bit = resource == VIDEO_RESOURCE_4K ? 2 : 1;
  int r;
  /* Callback registration belongs to the client lifetime, not each capture.
   * Repeated clear/register cycles can block inside the firmware on a switch. */
  if (!(g_ra_registered & registered_bit)) {
    r = p_RaSet(resource, resource_callback, NULL);
    if (r < 0) return r;
    g_ra_registered |= registered_bit;
  }
  r = p_RaCheck(resource, "RUNNING");
  /* Only 1 is the observed executable result. In particular, 2 does not
   * establish that this client already owns a RUNNING resource. */
  if (r != 1) return r < 0 ? r : (int)0x81950008;
  {
    atomic_store(&g_ra_wait_running, 1);
    atomic_store(&g_ra_event, 0);
    r = p_RaState(resource, "RUNNING", NULL, getpid());
    if (r < 0) { resource_release(); return r; }
    g_ra_owned = 1;
    r = resource_wait();
    if (r < 0) { resource_release(); return r; }
  }
  LOG("avcap: ResourceArbitrator 0x%x RUNNING", resource);
  return 0;
}

int avcap_last_error(void) { return g_err; }
int avcap_resource_id(void) { return g_video ? atomic_load(&g_ra_resource) : -1; }

static void *resolve(const char *name) {
  void *p = dlsym(g_lib, name);
  if (!p) LOG("avcap: missing %s: %s", name, dlerror());
  return p;
}

int avcap_load(void) {
  if (g_lib) return 0;
  /* Avcap2 imports Ipmi; load its dependency before resolving the wrapper. */
  g_ipmi = dlopen("libSceIpmi.sprx", RTLD_NOW | RTLD_GLOBAL);
  if (!g_ipmi) { LOG("avcap: Ipmi load failed: %s", dlerror()); return g_err = -1; }
  g_lib = dlopen("libSceAvcap2.sprx", RTLD_NOW | RTLD_GLOBAL);
  if (!g_lib) { LOG("avcap: load failed: %s", dlerror()); return g_err = -1; }
  p_Initialize = resolve("sceAvcap2Initialize");
  p_Terminate = resolve("sceAvcap2Terminate");
  p_OpenVideo = resolve("sceAvcap2OpenVideo");
  p_Start = resolve("sceAvcap2Start");
  p_Stop = resolve("sceAvcap2Stop");
  p_Close = resolve("sceAvcap2Close");
  p_ReadVideo = resolve("sceAvcap2ReadVideo");
  p_GetVideoOutMode = resolve("sceAvcap2GetVideoOutMode");
  p_GetHeaders = resolve("sceAvcap2GetNonVclNalUnitStream");
  p_RequestKeyFrame = resolve("sceAvcap2RequestKeyFrame");
  g_kernel = dlopen("libkernel.sprx", RTLD_NOW | RTLD_GLOBAL);
  p_ReadTsc = g_kernel ? dlsym(g_kernel, "sceKernelReadTsc") : NULL;
  uint64_t (*frequency)(void) = g_kernel ? dlsym(g_kernel, "sceKernelGetTscFrequency") : NULL;
  g_tsc_frequency = frequency ? frequency() : 0;
  if (!p_Initialize || !p_Terminate || !p_OpenVideo || !p_Start ||
      !p_Stop || !p_Close || !p_ReadVideo || !p_GetVideoOutMode || !p_GetHeaders ||
      !p_RequestKeyFrame || !p_ReadTsc || !g_tsc_frequency) {
    dlclose(g_lib); g_lib = NULL; return g_err = -1;
  }
  return g_err = 0;
}

int avcap_init(void) {
  if (g_initialized) return 0;
  if (!g_lib && avcap_load() < 0) return g_err;
  int r = p_Initialize();
  LOG("avcap: Initialize -> 0x%x", r);
  if (r >= 0) g_initialized = 1;
  g_err = r;
  return r < 0 ? r : 0;
}

static void set32(uint8_t *p, size_t off, uint32_t value) {
  memcpy(p + off, &value, sizeof(value));
}

/* Full versioned record from RemoteplayDaemon 0x57770. These sizes are
 * mandatory. Output mode is queried after Initialize. The source resource
 * must be RUNNING before OpenVideo; see docs/AVCAP2.md for runtime evidence. */
static void video_params(uint8_t p[0x2e8], const avcap_config *cfg, int mode,
                         unsigned resolution, int resource) {
  static const unsigned sizes[][2] = {
    {0,0x2e0},{8,0x28},{0x30,0x58},{0x38,0x18},{0x50,0x10},
    {0x60,0x18},{0x88,0x30},{0xb8,0xe0},{0xc0,0x20},{0xe0,0x20},
    {0x100,0x20},{0x120,0x18},{0x188,0x10},{0x198,0x50},
    {0x1e8,0xf8},{0x1f0,0x28},{0x218,0x88},{0x2a8,0x10},{0x2b8,0x10}
  };
  memset(p, 0, 0x2e8);
  for (size_t i=0; i<sizeof(sizes)/sizeof(sizes[0]); ++i) {
    size_t at = sizes[i][0];
    size_t dst = at >= 0x198 ? at + AVCAP_LAYOUT_SHIFT : at;
    uint32_t size = sizes[i][1];
    if (at == 0 || at == 0xb8) size += AVCAP_LAYOUT_SHIFT;
    set32(p, dst, size);
  }
  set32(p, 0x14, 2); /* Remote Play source */
  set32(p, 0x18, resolution);
  set32(p, 0x1c, cfg->fps == 60);
  set32(p, 0x24, 0); /* AVC */
  set32(p, 0x28, (uint32_t)resource); /* active ResourceArbitrator ID */
  set32(p, 0x40, 1); set32(p, 0x44, 245760u/(unsigned)cfg->fps/60u);
  set32(p, 0x48, 1); set32(p, 0x4c, 1400*8);
  set32(p, 0x94, 600); /* periodic IDR interval */
  /* The reference-picture budget participates in native AVC level selection.
   * Nine 4K pictures would force level 6.0; four fit level 5.1/5.2 at 30/60 Hz. */
  set32(p, 0x58, 1); set32(p, 0x5c, cfg->height >= 2160 ? 4 : 9); set32(p, 0x68, 1);
  uint32_t bps = (uint32_t)cfg->bitrate * 1000u;
  set32(p, 0xc8, (uint32_t)((float)bps/1.12f)); set32(p, 0xcc, bps);
  uint32_t frame_bits = (uint32_t)((uint64_t)bps*1001u/((unsigned)cfg->fps*1000u));
  set32(p, 0xd0, frame_bits); set32(p, 0xd4, 35);
  set32(p, 0xd8, 0x33);
  set32(p, 0x108, 1); set32(p, 0x10c, frame_bits/8); set32(p, 0x128, 1); set32(p, 0x12c, 25);
  memset(p+0x220+AVCAP_LAYOUT_SHIFT, 0xff, 0x80);
  set32(p, 0x2a0+AVCAP_LAYOUT_SHIFT, (uint32_t)mode);
  set32(p, 0x2a4+AVCAP_LAYOUT_SHIFT, 2);
  set32(p, 0x2b0+AVCAP_LAYOUT_SHIFT, 1);
  p[0x2b4+AVCAP_LAYOUT_SHIFT] = 1; p[0x2b5+AVCAP_LAYOUT_SHIFT] = 1;
  p[0x2c0+AVCAP_LAYOUT_SHIFT] = 1;
  set32(p, 0x2c4+AVCAP_LAYOUT_SHIFT, 110);
}

int avcap_open(const avcap_config *cfg) {
  static const struct { int w,h; unsigned code; } resolutions[] = {
    {640,360,1},{960,540,2},{1280,720,3},{1920,1080,4},
    {2560,1440,5},{3840,2160,6}
  };
  if (!cfg || !g_initialized || g_video ||
      (cfg->fps != 30 && cfg->fps != 60) || cfg->bitrate <= 0 ||
      (unsigned)cfg->bitrate > UINT32_MAX/1000u) return g_err = AVCAP_INVALID;
  unsigned resolution = 0;
  for (size_t i=0; i<sizeof(resolutions)/sizeof(resolutions[0]); ++i)
    if (cfg->width == resolutions[i].w && cfg->height == resolutions[i].h)
      resolution = resolutions[i].code;
  if (!resolution) return g_err = AVCAP_INVALID;
  int mode = -1;
  int r = p_GetVideoOutMode(&mode);
  LOG("avcap: GetVideoOutMode -> 0x%x mode=0x%x", r, mode);
  if (r < 0) return g_err = r;
  /* Firmware's RemotePlay 4K allocation requests a scaninType=3 tap. The
   * default resource guarantees only 1080p; higher modes need the larger tap. */
  int resource = resolution >= 5 ? VIDEO_RESOURCE_4K : VIDEO_RESOURCE;
  r = resource_acquire(resource);
  if (r < 0) return g_err = r;
  uint8_t params[0x2e8];
  video_params(params, cfg, mode, resolution, resource);
  void *handle = NULL;
  r = p_OpenVideo(&handle, params, 0);
  LOG("avcap: OpenVideo %dx%d@%d %d kbps mode=0x%x -> 0x%x", cfg->width,
      cfg->height, cfg->fps, cfg->bitrate, mode, r);
  if (r < 0) { resource_release(); return g_err = r; }
  if (!handle) { resource_release(); return g_err = -1; }
  uint8_t headers[0x1a8] = {0};
  set32(headers, 0, sizeof(headers));
  r = p_GetHeaders(handle, headers);
  g_headers_len = 0;
  if (r >= 0) {
    const size_t offsets[] = {0x10, 0x98};
    for (unsigned i=0; i<2; ++i) {
      uint64_t len;
      memcpy(&len, headers+offsets[i], sizeof(len));
      if (!len || len > 128 || (headers[offsets[i]+8]&31) != 7+i) {
        r = AVCAP_INVALID; break;
      }
      memcpy(g_headers+g_headers_len, "\0\0\0\1", 4);
      g_headers_len += 4;
      memcpy(g_headers+g_headers_len, headers+offsets[i]+8, (size_t)len);
      g_headers_len += (size_t)len;
    }
  }
  LOG("avcap: NonVcl headers -> 0x%x (%zu bytes)", r, g_headers_len);
  if (r < 0) { LOG("avcap: Close after open failure -> 0x%x", p_Close(handle)); resource_release(); g_headers_len=0; return g_err=r; }
  r = p_Start(handle);
  LOG("avcap: Start -> 0x%x", r);
  if (r < 0) { LOG("avcap: Close after open failure -> 0x%x", p_Close(handle)); resource_release(); return g_err = r; }
  g_video = handle;
  return g_err = 0;
}

static int video_timestamp(uint64_t ticks, uint64_t *us) {
  __int128 mapped = (__int128)g_target_origin + (__int128)ticks - g_source_origin;
  if (mapped < 0 || mapped > UINT64_MAX) return -1;
  __uint128_t converted = (__uint128_t)mapped * 1000000u / 240000u;
  if (converted > UINT64_MAX) return -1;
  *us = (uint64_t)converted;
  return 0;
}
static int has_idr(const uint8_t *p, size_t n) {
  for (size_t i=0; i+3<n; ++i)
    if (p[i]==0 && p[i+1]==0 && p[i+2]==1 && (p[i+3]&31)==5) return 1;
  return 0;
}

int avcap_read_video(uint8_t *buf, size_t size, avcap_frame *fr) {
  if (!g_video || !buf || !size || !fr) return g_err = AVCAP_INVALID;
  uint8_t info[0x80] = {0};
  int r = p_ReadVideo(g_video, buf, size, info, 1); /* nonblocking */
  if (r == 0 || r == AVCAP_EMPTY || r == AVCAP_OVERRUN) return 0;
  if (r < 0) return g_err = r;
  if ((size_t)r > size) return g_err = AVCAP_INVALID;
  uint64_t pts, dts;
  memcpy(&pts, info+8, 8); memcpy(&dts, info+0x10, 8);
  /* Some encoder modes retain a media counter while their device is idle.
   * Anchor the first presentation timestamp to current TSC for every session,
   * then preserve native cadence and PTS/DTS spacing. This prevents a resolution
   * switch from leaving video seconds behind audio. First-frame delivery has
   * an unmeasured capture/encode delay; it is not a precise latency calibration. */
  if (!g_clock_set) {
    if (!p_ReadTsc || !g_tsc_frequency) return g_err = AVCAP_INVALID;
    __uint128_t target = (__uint128_t)p_ReadTsc() * 240000u / g_tsc_frequency;
    if (target > UINT64_MAX) return g_err = AVCAP_INVALID;
    g_source_origin = pts; g_target_origin = (uint64_t)target;
    g_clock_set = 1;
  }
  if (video_timestamp(pts, &fr->pts_us) || video_timestamp(dts, &fr->dts_us))
    return g_err = AVCAP_INVALID;
  fr->len = (size_t)r;
  fr->keyframe = has_idr(buf, fr->len);
  /* Remote Play's default encoder configuration emits only an initial IDR.
   * Request another every two seconds of captured media so new viewers can
   * start. RequestKeyFrame(handle) is the exported one-argument native API. */
  if (!g_have_keyframe_clock || fr->keyframe || fr->pts_us < g_keyframe_clock_us) {
    g_keyframe_clock_us = fr->pts_us;
    g_have_keyframe_clock = 1;
  } else if (fr->pts_us-g_keyframe_clock_us >= KEYFRAME_INTERVAL_US) {
    int kr = p_RequestKeyFrame(g_video);
    if (kr < 0) {
      LOG("avcap: RequestKeyFrame -> 0x%x", kr);
      return g_err = kr;
    }
    g_keyframe_clock_us = fr->pts_us;
  }
  /* The encoder emits slice NALs only. Repeat native SPS/PPS at each IDR so
   * the transport can initialize and late viewers can decode independently. */
  if (fr->keyframe && g_headers_len) {
    if (size-fr->len < g_headers_len) return g_err = AVCAP_INVALID;
    memmove(buf+g_headers_len, buf, fr->len);
    memcpy(buf, g_headers, g_headers_len);
    fr->len += g_headers_len;
  }
  g_err = 0;
  return 1;
}

int avcap_request_keyframe(void) {
  if (!g_video) return AVCAP_INVALID;
  int r = p_RequestKeyFrame(g_video);
  if (r < 0) { LOG("avcap: on-demand RequestKeyFrame -> 0x%x", r); return r; }
  return 0;
}

void avcap_close(void) {
  if (g_video) {
    LOG("avcap: Stop -> 0x%x", p_Stop(g_video));
    LOG("avcap: Close -> 0x%x", p_Close(g_video));
    g_video = NULL;
  }
  g_headers_len = 0;
  g_have_keyframe_clock = 0;
  g_clock_set = 0;
  resource_release();
}
void avcap_terminate(void) {
  avcap_close();
  if (g_ra_registered & 1) p_RaClear(VIDEO_RESOURCE);
  if (g_ra_registered & 2) p_RaClear(VIDEO_RESOURCE_4K);
  g_ra_registered = 0;
  if (g_initialized) { p_Terminate(); g_initialized = 0; }
}
