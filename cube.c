/*
 * cube.c - rotating textured Gouraud cube on the SiS 300 (tested on SIS630 IGP) 3D hardware
 *
 * Build (DOS Open Watcom): wmake
 * Build DJGPP: make -f Makefile.djgpp
 *
 * Usage: cube [/flip] [/single] [/novsync] [/notq] [/nosync]
 *             [/replace] [/notex] [/affine] [/nodepth] [/one]
 *             [/800] [/1024] [/1280]
 *   /flip      page-flip with VBE 4F07 instead of blitting
 *   /single    no double buffering (will flicker)
 *   /novsync   don't wait for vertical retrace
 *   /notq      skip Turbo Queue setup
 *   /nosync    don't wait for engine idle after every triangle (faster)
 *   /replace   texture environment REPLACE (texel only) instead of MODULATE
 *   /notex     untextured (vertex colors only)
 *   /affine    send w = 1 so the chip interpolates u/v without perspective
 *              (diagnostic: the quad diagonals bend, the texture swims)
 *   /nodepth   no Z buffer: the second cube is simply drawn over the first
 *              (shows what the depth buffer is fixing)
 *   /one       draw a single cube
 * 
 * Keys: P = pause, ESC = quit
 */

#include <conio.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __DJGPP__
#include <strings.h>
#define stricmp strcasecmp
#endif
#include <time.h>
#include "sis3d.h"

typedef struct { float x, y, z; } vec3;

/* cube geometry */
static const vec3 corner[8]=
{
	{ -1.0f, -1.0f, -1.0f },
	{  1.0f, -1.0f, -1.0f },
	{  1.0f,  1.0f, -1.0f },
	{ -1.0f,  1.0f, -1.0f },
	{ -1.0f, -1.0f,  1.0f },
	{  1.0f, -1.0f,  1.0f },
	{  1.0f,  1.0f,  1.0f },
	{ -1.0f,  1.0f,  1.0f }
};

typedef struct
{
	int idx[4];
	vec3 normal;
} Face_t;

static const Face_t faces[6]=
{
	{ { 1, 2, 6, 5 }, {  1.0f,  0.0f,  0.0f } }, /* +X */
	{ { 0, 4, 7, 3 }, { -1.0f,  0.0f,  0.0f } }, /* -X */
	{ { 3, 7, 6, 2 }, {  0.0f,  1.0f,  0.0f } }, /* +Y */
	{ { 0, 1, 5, 4 }, {  0.0f, -1.0f,  0.0f } }, /* -Y */
	{ { 4, 5, 6, 7 }, {  0.0f,  0.0f,  1.0f } }, /* +Z */
	{ { 0, 3, 2, 1 }, {  0.0f,  0.0f, -1.0f } }  /* -Z */
};

static const float uv[4][2]=
{
	{ 0.0f, 0.0f },
	{ 0.0f, 1.0f },
	{ 1.0f, 1.0f },
	{ 1.0f, 0.0f }
};

/* vector helpers */
static float Dot3(vec3 a, vec3 b)
{
	return a.x*b.x+a.y*b.y+a.z*b.z;
}

static vec3 Normalize3(vec3 v)
{
	float l=(float)sqrt(Dot3(v, v));
	vec3 r;

	r.x=v.x/l;
	r.y=v.y/l;
	r.z=v.z/l;
	return r;
}

/* rotate about Y by (sy, cy), then about X by (sx, cx) */
static vec3 RotateYX(vec3 v, float sy, float cy, float sx, float cx)
{
	vec3 r;
	float x1=v.x*cy+v.z*sy;
	float z1=-v.x*sy+v.z*cy;

	r.x=x1;
	r.y=v.y*cx-z1*sx;
	r.z=v.y*sx+z1*cx;
	return r;
}

/* procedural texture */
#define TEX_SIZE 128
static unsigned long gTexels[TEX_SIZE*TEX_SIZE];

/* Light/dark checkerboard with grid lines, a red ring, and a yellow marker in
 * the U=0,V=0 corner so mapping orientation is obvious. Gray-ish on purpose:
 * modulate then shows the vertex colors through it. */
static void MakeTexture(void)
{
	int x, y;

	for(y=0;y<TEX_SIZE;y++)
	{
		for(x=0;x<TEX_SIZE;x++)
		{
			int checker=((x>>4)+(y>>4))&1;
			int dx=x-TEX_SIZE/2, dy=y-TEX_SIZE/2;
			int d2=dx*dx+dy*dy;
			unsigned r, g, b;

			if(checker) { r=255; g=255; b=255; }
			else { r=150; g=150; b=165; }

            /* grid lines */
			if((x&15)==0||(y&15)==0) r=g=b=50;

			/* ring       */
			if(d2>=50*50&&d2<=58*58) { r=210; g=40; b=40; }

			/* U=0,V=0    */
			if(x<14&&y<14) { r=255; g=215; b=0; }

			gTexels[y*TEX_SIZE+x]=0xFF000000UL|((unsigned long)r<<16)|((unsigned long)g<<8)|(unsigned long)b;
		}
	}
}

/* rendering */
static int Clamp255(float v)
{
	int i=(int)v;

	if(i<0)
		return 0;
	if(i>255)
		return 255;
	return i;
}

#define Z_NEAR 2.0f
#define Z_FAR 12.0f

static float WindowZ(float eyeZ)
{
	return (Z_FAR/(Z_FAR-Z_NEAR))*(1.0f-Z_NEAR/eyeZ);
}

static void SetVertex2D(SIS3DVertex_t *vertex, float x, float y, unsigned long color)
{
	vertex->x=x;
	vertex->y=y;
	vertex->z=0.0f;
	vertex->w=1.0f;
	vertex->u=0.0f;
	vertex->v=0.0f;
	vertex->color=color;
}

/* Vertical gradient background from two triangles (untextured). */
static void DrawBackground(SIS3D_t *dev, int w, int h)
{
	SIS3DVertex_t tl, tr, bl, br;
	unsigned long top=SIS3D_RGB(8, 8, 36);
	unsigned long bot=SIS3D_RGB(70, 24, 90);

	SetVertex2D(&tl, 0.0f, 0.0f, top);
	SetVertex2D(&tr, (float)w, 0.0f, top);
	SetVertex2D(&bl, 0.0f, (float)h, bot);
	SetVertex2D(&br, (float)w, (float)h, bot);

	SIS3DTriangle(dev, &tl, &tr, &bl);
	SIS3DTriangle(dev, &tr, &br, &bl);
}

/* style 0: bright where the corner coordinate is positive; style 1: inverted */
static void DrawCube(SIS3D_t *dev, int w, int h, float ax, float ay, float scale, int style, int affine)
{
	const float dist=5.5f;		/* camera distance */
	const float focal=(float)h;	/* projection scale (~53 deg vfov) */
	const vec3 light={-0.40f, 0.60f, -0.70f};
	vec3 lit=Normalize3(light);
	float sy=(float)sin(ay), cy=(float)cos(ay);
	float sx=(float)sin(ax), cx=(float)cos(ax);
	vec3 pos[8];
	SIS3DVertex_t sv[4];
	unsigned char base[8][3];
	int i, f;

	/* base color per corner: RGB cube, so Gouraud interpolation shows through the (modulated) texture */
	for(i=0;i<8;i++)
	{
		int px=corner[i].x>0.0f, py=corner[i].y>0.0f, pz=corner[i].z>0.0f;

		if(style) { px=!px; py=!py; pz=!pz; }

		base[i][0]=px?255:110;
		base[i][1]=py?255:110;
		base[i][2]=pz?255:110;

		pos[i]=RotateYX(corner[i], sy, cy, sx, cx);

		if(style) { pos[i].x-=0.5f; pos[i].y-=0.5f; }
		else { pos[i].x+=0.5f; pos[i].y+=0.5f; }

		pos[i].x*=scale;
		pos[i].y*=scale;
		pos[i].z*=scale;

		pos[i].z+=dist;
	}

	for(f=0;f<6;f++)
	{
		const Face_t *facedata=&faces[f];
		vec3 n=RotateYX(facedata->normal, sy, cy, sx, cx);
		vec3 center;
		float shade;
		int k;

		center.x=(pos[facedata->idx[0]].x+pos[facedata->idx[2]].x)*0.5f;
		center.y=(pos[facedata->idx[0]].y+pos[facedata->idx[2]].y)*0.5f;
		center.z=(pos[facedata->idx[0]].z+pos[facedata->idx[2]].z)*0.5f;

		if(Dot3(n, center)>=0.0f) /* facing away from the camera */
			continue;

		shade=Dot3(n, lit);

		if(shade<0.0f)
			shade=0.0f;

		shade=0.35f+0.65f*shade;

		for(k=0;k<4;k++)
		{
			int ci=facedata->idx[k];
			SIS3DVertex_t *s=&sv[k];

			s->x=(float)w*0.5f+pos[ci].x*focal/pos[ci].z;
			s->y=(float)h*0.5f-pos[ci].y*focal/pos[ci].z;
			s->z=WindowZ(pos[ci].z);
			s->w=affine?1.0f:1.0f/pos[ci].z;

			s->u=uv[k][0];
			s->v=uv[k][1];

			s->color=SIS3D_RGB(Clamp255(base[ci][0]*shade), Clamp255(base[ci][1]*shade), Clamp255(base[ci][2]*shade));
		}

		SIS3DTriangle(dev, &sv[0], &sv[1], &sv[2]);
		SIS3DTriangle(dev, &sv[0], &sv[2], &sv[3]);
	}
}

int main(int argc, char **argv)
{
	SIS3DConfig_t cfg;
	SIS3DInfo_t info;
	SIS3DTexture_t tex;
	SIS3D_t *dev;

	int paused=0, running=1, i;

	int useTex=1, affine=0, texenv=SIS3D_TEXENV_MODULATE, oneCube=0;

	clock_t t0, t1;
	long frames=0;

	float ax=0.4f, ay=0.0f;

	SIS3DConfigDefaults(&cfg);

	for(i=1;i<argc;i++)
	{
		if(!stricmp(argv[i], "/flip"))
			cfg.presentMode=SIS3D_PRESENT_FLIP;
		else if(!stricmp(argv[i], "/single"))
			cfg.doubleBuffer=0;
		else if(!stricmp(argv[i], "/novsync"))
			cfg.vsync=0;
		else if(!stricmp(argv[i], "/notq"))
			cfg.useTurboQueue=0;
		else if(!stricmp(argv[i], "/nosync"))
			cfg.syncEachTriangle=0;
		else if(!stricmp(argv[i], "/replace"))
			texenv=SIS3D_TEXENV_REPLACE;
		else if(!stricmp(argv[i], "/notex"))
			useTex=0;
		else if(!stricmp(argv[i], "/affine"))
			affine=1;
		else if(!stricmp(argv[i], "/nodepth"))
			cfg.depthBuffer=0;
		else if(!stricmp(argv[i], "/one"))
			oneCube=1;
		else if(!stricmp(argv[i], "/800"))
		{
			cfg.width=800;
			cfg.height=600;
		}
		else if(!stricmp(argv[i], "/1024"))
		{
			cfg.width=1024;
			cfg.height=768;
		}
		else if(!stricmp(argv[i], "/1280"))
		{
			cfg.width=1280;
			cfg.height=1024;
		}
	}

	dev=SIS3DOpen(&cfg);

	if(!dev)
	{
		printf("SIS3DOpen failed: %s\n", SIS3DError());
		return 1;
	}

	if(useTex)
	{
		MakeTexture();

		if(!SIS3DTextureCreate(dev, &tex, TEX_SIZE, TEX_SIZE, SIS3D_TEX_ARGB8888, gTexels))
		{
			char err[160];

			strncpy(err, SIS3DError(), sizeof(err)-1);
			err[sizeof(err)-1]=0;

			SIS3DClose(dev);

			printf("texture upload failed: %s\n", err);

			return 1;
		}

		SIS3DSetTextureEnv(dev, texenv);
	}

	SIS3DGetInfo(dev, &info);

	t0=clock();
	while(running)
	{
		if(kbhit())
		{
			int k=getch();

			if(k==27)
				running=0;
			else if(k=='p'||k=='P')
				paused=!paused;
		}

		if(!paused)
		{
			ay+=0.025f;
			ax+=0.017f;
		}

		if(!SIS3DClear(dev, SIS3D_CLEAR_COLOR|(info.depthBuffer?SIS3D_CLEAR_DEPTH:0), SIS3D_RGB(0, 0, 0)))
			break;

		/* background: untextured, no depth test/write */
		if(useTex&&!SIS3DSetTexture(dev, NULL))
			break;

		if(info.depthBuffer&&!SIS3DSetDepth(dev, 0, 0))
			break;

		DrawBackground(dev, info.width, info.height);

		/* cube(s): textured, depth test/write */
		if(info.depthBuffer&&!SIS3DSetDepth(dev, 1, 1))
			break;

		if(useTex&&!SIS3DSetTexture(dev, &tex))
			break;

		DrawCube(dev, info.width, info.height, ax, ay, 1.0f, 0, affine);

		if(!oneCube)
			DrawCube(dev, info.width, info.height, 0.9f-ax*0.6f, -ay*0.8f, 1.3f, 1, affine);

		if(!SIS3DPresent(dev))
			break;

		frames++;
	}
	t1=clock();

	SIS3DGetInfo(dev, &info); /* present mode may have fallen back */
	{
		char err[160];

		strncpy(err, SIS3DError(), sizeof(err)-1);
		err[sizeof(err)-1]=0;

		SIS3DClose(dev);

		if(err[0])
			printf("stopped: %s\n", err);
	}

	printf("SiS630 at %d:%d.%d  %dx%d  pitch %u  vram %lu KB\n", info.pciBus, info.pciDev, info.pciFunc, info.width, info.height, info.pitch, info.vramKB);
	printf("double buffer: %s, present: %s, turbo queue: %s\n", info.doubleBuffer?"yes":"no", info.presentMode==SIS3D_PRESENT_FLIP?"flip":"blit", info.turboQueue?"on":"off");
	printf("depth buffer: %s\n", info.depthBuffer?"16-bit":"off");
	printf("texturing: %s%s, texture memory left: %lu KB\n", useTex?(texenv==SIS3D_TEXENV_MODULATE?"modulate":"replace"):"off", affine?" (affine)":"", info.textureMemFree/1024UL);

	if(t1>t0&&frames>0)
		printf("%ld frames, %.1f fps average\n", frames, (double)frames*CLOCKS_PER_SEC/(double)(t1-t0));

	return 0;
}
