/*
 * sis3d.h - minimal 3D API for the SiS 630 (SiS 300-series) accelerator
 *           Open Watcom C, 32-bit DOS (DOS/4GW, DOS/32A, PMODE/W).
 *
 * Typical use:
 *
 *     SIS3DConfig_t cfg;
 *     SIS3D_t *gpu;
 *
 *     SIS3DConfigDefaults(&cfg);
 *     gpu = SIS3DOpen(&cfg);
 *     if (!gpu) { puts(SIS3DError()); return 1; }
 *
 *     while (running) {
 *         SIS3DClear(gpu, SIS3D_CLEAR_COLOR | SIS3D_CLEAR_DEPTH,
 *                     SIS3D_RGB(0, 0, 32));
 *         SIS3DTriangle(gpu, &a, &b, &c);       // screen-space vertices
 *         SIS3DPresent(gpu);
 *     }
 *     SIS3DClose(gpu);                           // restores text mode
 *
 * Coordinates are screen space: x right, y down, in pixels, origin top-left.
 *
 * Depth: a 16-bit Z buffer is allocated by default (SIS3DConfig_t.depthBuffer).
 * Vertex z is window-space depth normalized to 0..1, 0 = near, 1 = far, and
 * must be affine in screen space (the reciprocal-depth form a projection
 * matrix produces, not linear eye-space z). Depth test and write start out
 * enabled with a LESS comparison; SIS3DSetDepth() and
 * SIS3DSetDepthFunc() change that. Face culling is not exposed: cull on
 * the CPU.
 *
 * Texturing (one unit):
 *
 *     SIS3DTexture_t tex;
 *     SIS3DTextureCreate(gpu, &tex, 128, 128, SIS3D_TEX_ARGB8888, pixels);
 *     SIS3DSetTextureEnv(gpu, SIS3D_TEXENV_MODULATE);   // texel * vertex color
 *     SIS3DSetTexture(gpu, &tex);                        // NULL = untextured
 *     SIS3DTriangle(...);       // vertices carry w, u, v
 *
 * Vertex w is the reciprocal of eye-space depth (1 / clip-w), exactly what
 * Mesa feeds the chip; u and v are raw 0..1 texture coordinates (not divided
 * by w): the hardware does the perspective divide. For untextured or purely
 * 2D geometry use w = 1.0.
 */
#ifndef _SIS3D_H_
#define _SIS3D_H_

#ifdef __cplusplus
extern "C"
{
#endif

typedef struct SIS3D_s SIS3D_t;	/* opaque device handle */

/* How a finished back buffer reaches the screen. */
#define SIS3D_PRESENT_BLIT	0	/* 2D-engine copy back -> front (default) */
#define SIS3D_PRESENT_FLIP	1	/* VBE 4F07 display-start page flip       */

typedef struct
{
	int width;					/* 640, 800, 1024 or 1280 (16 bpp, 5:6:5) */
	int height;					/* 480, 600, 768 or 1024 (must match width) */
	int doubleBuffer;			/* 1 = render to an off-screen back buffer */
	int presentMode;			/* SIS3D_PRESENT_*, ignored if !doubleBuffer */
	int vsync;					/* 1 = sync present to vertical retrace */
	int useTurboQueue;			/* 1 = set up the 512K Turbo Queue (SR26/SR27) */
	int syncEachTriangle;		/* 1 = wait for engine idle after every triangle (slower, safest; default) */
	int depthBuffer;			/* 1 = allocate a 16-bit Z buffer (default) */
} SIS3DConfig_t;

/* Vertex format */
typedef struct
{
	float x, y, z, w;
	float u, v;
	unsigned long color;
} SIS3DVertex_t;

/* Texel formats */
#define SIS3D_TEX_ARGB8888		0
#define SIS3D_TEX_RGB565		1

/* How the texel combines with the interpolated vertex color. */
#define SIS3D_TEXENV_MODULATE	0	/* color = texel * vertex */
#define SIS3D_TEXENV_REPLACE	1	/* color = texel */

/* A texture living in video RAM. Treat the fields as read-only. */
typedef struct
{
	unsigned long offset;			/* byte offset in video RAM */
	int width, height;
	int format;
	unsigned long setBits;			/* precomputed REG_3D_TextureSet value */
	unsigned long pitchBits;		/* precomputed REG_3D_TexturePitch0 */
} SIS3DTexture_t;

typedef struct
{
	int pciBus, pciDev, pciFunc;
	unsigned long fbPhys, mmioPhys;
	unsigned long vramKB;			/* shared video RAM detected (KB) */
	int width, height;
	unsigned pitch;					/* bytes per scanline */
	int doubleBuffer;
	int presentMode;				/* mode actually in use */
	int turboQueue;					/* 1 if the Turbo Queue was enabled */
	int depthBuffer;				/* 1 if a Z buffer is allocated */
	unsigned long textureMemFree;	/* bytes of video RAM left for textures */
} SIS3DInfo_t;

/* Pack color components (0-255) as 0xFFRRGGBB. */
#define SIS3D_RGB(r, g, b) (0xFF000000UL|((unsigned long)((r)&0xFF)<<16)|((unsigned long)((g)&0xFF)<<8)|(unsigned long)((b)&0xFF))

/* Fill cfg with defaults: 640x480x16, double buffered, blit present, vsync, Turbo Queue on. */
void SIS3DConfigDefaults(SIS3DConfig_t *cfg);

/* Detect the chip, set the video mode and bring up the 2D/3D engines.
	* Returns NULL on failure; the reason is in SIS3DError(). Nothing is left
	* half-initialised on failure (text mode is restored if it was changed). */
SIS3D_t *SIS3DOpen(const SIS3DConfig_t *cfg);

/* Wait for the engine to go idle, restore text mode, release the device. */
void SIS3DClose(SIS3D_t *dev);

/* Last error message (valid after a failing call, any device). */
const char *SIS3DError(void);

void SIS3DGetInfo(const SIS3D_t *dev, SIS3DInfo_t *info);

/* Clear flags for SIS3DClear(). */
#define SIS3D_CLEAR_COLOR	1
#define SIS3D_CLEAR_DEPTH	2

/* Clear the draw buffer's color (to argb) and/or the depth buffer (to far),
 * using the 2D engine. Asking for depth without a depth buffer is an error. */
int SIS3DClear(SIS3D_t *dev, int flags, unsigned long argb);

/* Draw a Gouraud-shaded triangle into the draw buffer. No culling. */
int SIS3DTriangle(SIS3D_t *dev, const SIS3DVertex_t *a, const SIS3DVertex_t *b, const SIS3DVertex_t *c);

/* Make the finished frame visible. With double buffering this blits or flips and (optionally) waits for vertical retrace.
 * Without it, it only waits for the engine. Rendering for the next frame may be queued immediately. */
int SIS3DPresent(SIS3D_t *dev);

/* Block until the 2D/3D engines are idle. */
int SIS3DWaitIdle(SIS3D_t *dev);

/* Depth comparison: a fragment passes if its z is <func> the stored z. */
#define SIS3D_DEPTH_NEVER		0
#define SIS3D_DEPTH_LESS		1	/* default */
#define SIS3D_DEPTH_EQUAL		2
#define SIS3D_DEPTH_LEQUAL		3
#define SIS3D_DEPTH_GREATER		4
#define SIS3D_DEPTH_NOTEQUAL	5
#define SIS3D_DEPTH_GEQUAL		6
#define SIS3D_DEPTH_ALWAYS		7

/* Enable depth testing and/or depth writing independently. */
int SIS3DSetDepth(SIS3D_t *dev, int test, int write);

/* Select the depth comparison (SIS3D_DEPTH_*). */
int SIS3DSetDepthFunc(SIS3D_t *dev, int func);

/* Allocate video RAM for a texture and optionally upload pixels (width * height texels in the given format).
 * Width and height must be powers of two, up to 1024. Returns 0 on failure (see SIS3DError()). */
int SIS3DTextureCreate(SIS3D_t *dev, SIS3DTexture_t *tex, int width, int height, int format, const void *pixels);

/* CPU pointer to the texture's texels in video RAM (write through this, then call SIS3DTextureInvalidate()).
 * Returns NULL under DJGPP; upload initial pixels with SIS3DTextureCreate instead. */
volatile void *SIS3DTexturePixels(const SIS3D_t *dev, const SIS3DTexture_t *tex);

/* Flush the chip's texture cache after changing texels via the CPU. */
int SIS3DTextureInvalidate(SIS3D_t *dev);

/* Release every texture (video RAM heap reset). Unbinds the current texture. */
void SIS3DTexturesReset(SIS3D_t *dev);

/* Select the texture used by following triangles; NULL disables texturing. */
int SIS3DSetTexture(SIS3D_t *dev, const SIS3DTexture_t *tex);

/* SIS3D_TEXENV_MODULATE (default) or SIS3D_TEXENV_REPLACE. Takes effect immediately if a texture is bound. */
int SIS3DSetTextureEnv(SIS3D_t *dev, int env);

#ifdef __cplusplus
}
#endif

#endif
