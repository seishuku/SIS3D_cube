/*
 * sis3d.c - SiS 630 (SiS 300-series) 3D accelerator layer, Open Watcom C and DJGPP
 *
 * Register sequences follow the Mesa "sis" DRI driver and xf86-video-sis.
 */

#include <conio.h>
#include <dos.h>
#ifndef __DJGPP__
#include <i86.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __DJGPP__
#include <dpmi.h>
#include <go32.h>
#include <pc.h>
#endif
#include "sis3d.h"
#include "sis_reg.h"

#ifdef __DJGPP__
#ifndef inp
#define inp(port) inportb(port)
#endif
#ifndef outp
#define outp(port, value) outportb(port, value)
#endif
#ifndef inpd
#define inpd(port) inportl(port)
#endif
#ifndef outpd
#define outpd(port, value) outportl(port, value)
#endif
#ifndef int386
#define int386 int86
#endif
#endif

#define VBE_LFB_BIT			0x4000

#define TQ_SIZE_KB			512UL

#define TEX_ALIGN			256UL
#define TEX_MAX_SIZE		1024

/* PCI */
#define SIS_VENDOR_ID		0x1039
#define SIS630_VGA_ID 		0x6300

/* Extended VGA sequencer */
#define SISSR				0x3C4
#define SR_UNLOCK			0x05	/* write 0x86; reads back 0xA1 when unlocked */
#define SR_MODULE_ENABLE	0x1E	/* |= 0x5A : 2D, 3D, vertex fetch, parser   */
#define SR_PCI_ENABLE		0x20	/* |= 0xA1 : linear addr, reloc IO, MMIO    */
#define SR_TQ_BASE			0x26	/* Turbo Queue base, low 8 bits             */
#define SR_TQ_CTRL			0x27
#define SR_MEMCFG			0x14

#define VERTEX_STRIDE		0x30UL
#define TEXTURE_NUM_USED_1	0x00001000UL

/* Device */
struct SIS3D_s
{
	/* hardware */
	volatile unsigned char *mmio;
	unsigned long mmioLinear;
	unsigned long fbPhys, mmioPhys, ioBase;
#ifdef __DJGPP__
	int linearSelector;
#endif
	int pciBus, pciDev, pciFunc;
	unsigned long vramKB;

	/* video mode */
	unsigned short vbeMode;
	int width, height;
	unsigned pitch;
	int modeSet;

	/* buffers: color surfaces at buf_off[0], buf_off[1] (bytes), then an
	 * optional 16-bit Z surface at z_offset (same pitch as color) */
	int doubleBuffer;
	int hasDepth;
	unsigned long zOffset;
	unsigned long zSet;			/* shadow of REG_3D_ZSet */
	int presentMode;
	int vsync;
	int useTQ, tqOn;
	unsigned long bufOffset[2];
	int drawIdx;				/* surface being rendered to */
	int dispIdx;				/* surface being displayed   */
	unsigned long virtY;

	int hung;					/* engine timed out; refuse further work */

	/* CPU view of video RAM (framebuffer BAR) and a bump heap for textures */
	volatile unsigned char *fb;
	unsigned long fbLinear;
	unsigned long heapStart, heapCur, heapEnd;

	/* 3D state */
	unsigned long tEnable; /* shadow of REG_3D_TEnable          */
	int syncTri;          /* wait for idle after each triangle */
	int texenv;            /* SIS3D_TEXENV_*                    */
	const SIS3DTexture_t *curTex;
};

#ifdef __DJGPP__
static unsigned long MMIORead32(const SIS3D_t *dev, unsigned long offset)
{
	unsigned long value;
	_movedatal(dev->linearSelector, dev->mmioLinear+offset, _my_ds(), (unsigned long)&value, 1);

	return value;
}

static void MMIOWrite32(const SIS3D_t *dev, unsigned long offset, unsigned long value)
{
	_movedatal(_my_ds(), (unsigned long)&value, dev->linearSelector, dev->mmioLinear+offset, 1);
}

static void MMIOWrite8(const SIS3D_t *dev, unsigned long offset, unsigned char value)
{
	_movedatab(_my_ds(), (unsigned long)&value, dev->linearSelector, dev->mmioLinear+offset, 1);
}

static void FBWrite(const SIS3D_t *dev, unsigned long offset, const void *source, unsigned long size)
{
	movedata(_my_ds(), (unsigned long)source, dev->linearSelector, dev->fbLinear+offset, size);
}

#define W32_READ(dev, offset) MMIORead32((dev), (offset))
#define W32_WRITE(dev, offset, value) MMIOWrite32((dev), (offset), (value))

#else
static unsigned long MMIORead32(const SIS3D_t *dev, unsigned long offset)
{
	return *(volatile unsigned long *)(dev->mmio+offset);
}

static void MMIOWrite32(const SIS3D_t *dev, unsigned long offset, unsigned long value)
{
	*(volatile unsigned long *)(dev->mmio+offset)=value;
}

static void MMIOWrite8(const SIS3D_t *dev, unsigned long offset, unsigned char value)
{
	*(volatile unsigned char *)(dev->mmio+offset)=value;
}

#define W32_READ(dev, offset) MMIORead32((dev), (offset))
#define W32_WRITE(dev, offset, value) MMIOWrite32((dev), (offset), (value))
#endif

/* Errors */
static char gErr[160]="";

static int fail(const char *msg)
{
	strncpy(gErr, msg, sizeof(gErr)-1);
	gErr[sizeof(gErr)-1]=0;
	return 0;
}

const char *SIS3DError(void)
{
	return gErr;
}

/* PCI */
static unsigned long PCIAddr(int bus, int dev, int func, int reg)
{
	return 0x80000000UL|((unsigned long)bus<<16)|((unsigned long)dev<<11)|((unsigned long)func<<8)|(unsigned long)(reg&0xFC);
}

static unsigned long PCIRead32(int bus, int dev, int func, int reg)
{
	outpd(0xCF8, PCIAddr(bus, dev, func, reg));
	return inpd(0xCFC);
}

static void PCIWrite32(int bus, int dev, int func, int reg, unsigned long v)
{
	outpd(0xCF8, PCIAddr(bus, dev, func, reg));
	outpd(0xCFC, v);
}

static int PCIFindSIS630(SIS3D_t *dev)
{
	int b, d;
	unsigned long id;

	outpd(0xCF8, 0x80000000UL);

	if(inpd(0xCF8)!=0x80000000UL)
		return fail("PCI configuration mechanism #1 not available");

	for(b=0;b<8;b++)
	{
		for(d=0;d<32;d++)
		{
			id=PCIRead32(b, d, 0, 0x00);

			if((id&0xFFFF)==SIS_VENDOR_ID&&(id>>16)==SIS630_VGA_ID)
			{
				dev->pciBus=b;
				dev->pciDev=d;
				dev->pciFunc=0;

				return 1;
			}
		}
	}

	return fail("SiS 630 VGA (PCI 1039:6300) not found");
}

static void PCIEnableSetBars(SIS3D_t *dev)
{
	unsigned long cmd=PCIRead32(dev->pciBus, dev->pciDev, dev->pciFunc, 0x04);

	/* IO, memory, bus master */
	PCIWrite32(dev->pciBus, dev->pciDev, dev->pciFunc, 0x04, cmd|0x07);

	dev->fbPhys=PCIRead32(dev->pciBus, dev->pciDev, dev->pciFunc, 0x10)&0xFFFFFFF0UL;
	dev->mmioPhys=PCIRead32(dev->pciBus, dev->pciDev, dev->pciFunc, 0x14)&0xFFFFFFF0UL;
	dev->ioBase=PCIRead32(dev->pciBus, dev->pciDev, dev->pciFunc, 0x18)&0xFFFFFFFCUL;
}

/* DPMI/VGA/VBE */
#ifdef __DJGPP__
static int DPMICreateLinearSelector(void)
{
	int selector=__dpmi_create_alias_descriptor(_my_ds());

	if(selector<0)
		return -1;

	if(__dpmi_set_segment_base_address(selector, 0)!=0||
	   __dpmi_set_segment_limit(selector, 0xFFFFFFFFUL)!=0)
	{
		__dpmi_free_ldt_descriptor(selector);
		return -1;
	}

	return selector;
}
#endif

static unsigned long DPMIMapPhys(unsigned long phys, unsigned long size)
{
#ifdef __DJGPP__
	__dpmi_meminfo info;

	info.address=phys;
	info.size=size;

	if(__dpmi_physical_address_mapping(&info)!=0)
		return 0;

	return info.address;
#else
	union REGS r;

	memset(&r, 0, sizeof(r));
	r.w.ax=0x0800;
	r.w.bx=(unsigned short)(phys>>16);
	r.w.cx=(unsigned short)(phys&0xFFFF);
	r.w.si=(unsigned short)(size>>16);
	r.w.di=(unsigned short)(size&0xFFFF);

	int386(0x31, &r, &r);

	if(r.x.cflag)
		return 0;

	return ((unsigned long)r.w.bx<<16)|r.w.cx;
#endif
}

static void DPMIUnmapPhys(unsigned long linear)
{
#ifdef __DJGPP__
	__dpmi_meminfo info;

	info.address=linear;
	info.size=0;
	__dpmi_free_physical_address_mapping(&info);
#else
	union REGS r;

	memset(&r, 0, sizeof(r));
	r.w.ax=0x0801;
	r.w.bx=(unsigned short)(linear>>16);
	r.w.cx=(unsigned short)(linear&0xFFFF);

	int386(0x31, &r, &r);
#endif
}

static unsigned char SRRead(unsigned char idx)
{
	outp(SISSR, idx);
	return (unsigned char)inp(SISSR+1);
}

static void SRWrite(unsigned char idx, unsigned char val)
{
	outp(SISSR, idx);
	outp(SISSR+1, val);
}

static int SISUnlockExtended(void)
{
	SRWrite(SR_UNLOCK, 0x86);
	return SRRead(SR_UNLOCK)==0xA1;
}

static int VBESetMode(unsigned short mode)
{
	union REGS r;

	memset(&r, 0, sizeof(r));
	r.w.ax=0x4F02;
	r.w.bx=mode|VBE_LFB_BIT;

	int386(0x10, &r, &r);

	return r.w.ax==0x004F;
}

static unsigned VBRGetPitch(void)
{
	union REGS r;

	memset(&r, 0, sizeof(r));
	r.w.ax=0x4F06;
	r.h.bl=0x01;

	int386(0x10, &r, &r);

	if(r.w.ax!=0x004F)
		return 0;

	return r.w.bx;
}

/* VBE 4F07: set display start. wait_retrace: BL=0x80, else BL=0x00. */
static int VBESetDisplayStart(int x, int y, int wait_retrace)
{
	union REGS r;

	memset(&r, 0, sizeof(r));
	r.w.ax=0x4F07;
	r.h.bl=wait_retrace ? 0x80 : 0x00;
	r.w.cx=(unsigned short)x;
	r.w.dx=(unsigned short)y;

	int386(0x10, &r, &r);

	return r.w.ax==0x004F;
}

static void SetTextMode(void)
{
	union REGS r;

	memset(&r, 0, sizeof(r));
	r.w.ax=0x0003;

	int386(0x10, &r, &r);
}

static void WaitVBlank(void)
{
	long n;

	n=400000L; /* leave a retrace already in progress */
	while((inp(0x3DA)&8)&&--n>0);

	n=4000000L; /* wait for the next one to start */
	while(!(inp(0x3DA)&8)&&--n>0);
}

/* Engine access and bring-up */

/* Wait for n free dwords in the command queue (Mesa: free = len - 20). */
static int WaitQueue(SIS3D_t *dev, long num)
{
	long spins=0;

	if(dev->hung)
		return 0;

	for(;;)
	{
		long avail=(long)(W32_READ(dev, REG_CommandQueue)&MASK_QueueLen)-20L;

		if(avail>=num)
			return 1;

		if(++spins>3000000L)
		{
			dev->hung=1;
			return fail("3D engine command queue timed out");
		}
	}
}

int SIS3DWaitIdle(SIS3D_t *dev)
{
	long spins=0;

	if(dev->hung)
		return 0;

	while((W32_READ(dev, REG_CommandQueue)&SiS_EngIdle)!=SiS_EngIdle)
	{
		if(++spins>6000000L)
		{
			dev->hung=1;

			return fail("3D engine never went idle");
		}
	}

	return 1;
}

/* Shared video RAM size in KB. Host bridge reg 0x63 bit7 = enabled,
 * bits 6:4 = size (2MB << n); reg 0x64 bits 5:4 == 3 -> 128-bit, x2.
 * Falls back to SR14. */
static unsigned long DetectVRamKB(void)
{
	unsigned long hb=PCIRead32(0, 0, 0, 0x00);
	unsigned long kb;

	if((hb&0xFFFF)==SIS_VENDOR_ID)
	{
		unsigned reg63=(unsigned)((PCIRead32(0, 0, 0, 0x60)>>24)&0xFF);
		unsigned reg64=(unsigned)(PCIRead32(0, 0, 0, 0x64)&0xFF);

		if(reg63&0x80)
		{
			kb=(1UL<<(((reg63&0x70)>>4)+21))/1024UL;

			if((reg64&0x30)==0x30)
				kb<<=1;

			return kb;
		}
	}

	return ((unsigned long)(SRRead(SR_MEMCFG)&0x3F)+1UL)*1024UL;
}

static void EngineEnable(void)
{
	SRWrite(SR_PCI_ENABLE, (unsigned char)(SRRead(SR_PCI_ENABLE)|0xA1));
	SRWrite(SR_MODULE_ENABLE, (unsigned char)(SRRead(SR_MODULE_ENABLE)|0x5A));
}

/* 512K Turbo Queue at the top of video RAM. */
static int TurboQueueEnable(unsigned long vramKB)
{
	unsigned long temp;

	if(vramKB<3072UL)
		return 0;

	temp=(vramKB/64UL)-8UL;
	
	SRWrite(SR_TQ_BASE, (unsigned char)(temp&0xFF));
	SRWrite(SR_TQ_CTRL, (SRRead(SR_TQ_CTRL)&0xFC)|(unsigned char)(0xF0|((temp>>8)&3)));

	return 1;
}

/* Buffers */
static unsigned long Pack565(unsigned long argb)
{
	unsigned long r=(argb>>16)&0xFF;
	unsigned long g=(argb>>8)&0xFF;
	unsigned long b=argb&0xFF;
	unsigned long p=((r>>3)<<11)|((g>>2)<<5)|(b>>3);

	return p|(p<<16); /* 16bpp pattern is replicated */
}

/* 3D destination: surface, pitch, color write mask. */
static int HWSetDestination(SIS3D_t *dev)
{
	if(!WaitQueue(dev, 6))
		return 0;

	W32_WRITE(dev, REG_3D_DstSet, LOP_COPY|DST_FORMAT_RGB_565|((unsigned long)dev->pitch>>2));
	W32_WRITE(dev, REG_3D_DstAlphaWriteMask, 0xFFFFFFFFUL);
	W32_WRITE(dev, REG_3D_DstAddress, dev->bufOffset[dev->drawIdx]>>1);

	return 1;
}

static int BlitDrawDisplay(SIS3D_t *dev)
{
	if(!WaitQueue(dev, 10))
		return 0;

	W32_WRITE(dev, REG_SRC_ADDR, dev->bufOffset[dev->drawIdx]);
	W32_WRITE(dev, REG_SRC_PITCH, (unsigned long)dev->pitch | BLIT_DEPTH_16);
	W32_WRITE(dev, REG_SRC_X_Y, 0);
	W32_WRITE(dev, REG_DST_X_Y, 0);
	W32_WRITE(dev, REG_DST_ADDR, dev->bufOffset[dev->dispIdx]);
	W32_WRITE(dev, REG_DST_PITCH_HEIGHT, (dev->virtY<<16)|(unsigned long)dev->pitch);
	W32_WRITE(dev, REG_WIDTH_HEIGHT, ((unsigned long)dev->height<<16)|(unsigned long)dev->width);
	W32_WRITE(dev, REG_BLIT_CMD, CMD_DIR_X_INC|CMD_DIR_Y_INC|CMD_ROP_SRC);
	W32_WRITE(dev, REG_CommandQueue, 0xFFFFFFFFUL);

	return 1;
}

/* 3D state and triangles */
static void MMIOWriteFloat(SIS3D_t *dev, unsigned long off, float f)
{
	union
	{
		float f;
		unsigned long u;
	} c;

	c.f=f;

	W32_WRITE(dev, off, c.u);
}

static int WriteTEnable(SIS3D_t *dev)
{
	if(!WaitQueue(dev, 2))
		return 0;

	W32_WRITE(dev, REG_3D_TEnable, dev->tEnable);

	return 1;
}

/* Static state for RGB565 color and Z16 depth surfaces: no stencil or blend.
 * Texturing is switched on per texture by SIS3DSetTexture(). */
static int HWSetupState(SIS3D_t *dev)
{
	if(!WaitQueue(dev, 45))
		return 0;

	dev->tEnable=MASK_DitherEnable|MASK_TexturePerspectiveEnable|MASK_TextureCacheEnable|MASK_FogPerspectiveEnable|(dev->hasDepth?(MASK_ZTestEnable|MASK_ZWriteEnable):0UL);
	W32_WRITE(dev, REG_3D_TEnable, dev->tEnable);
	W32_WRITE(dev, REG_3D_TEnable2, MASK_TextureMipmapBiasEnable);

	/* Z16, compare LESS, pitch in dwords; base address in dwords (Mesa: depth.pitch >> 2, depth.offset >> 2) */
	dev->zSet=SiS_Z_COMP_S_LT_B|SiS_ZFORMAT_Z16|(((unsigned long)dev->pitch>>2)&MASK_ZBufferPitch);
	W32_WRITE(dev, REG_3D_ZSet, dev->zSet);
	W32_WRITE(dev, REG_3D_ZStWriteMask, 0xFFFFFFFFUL);
	W32_WRITE(dev, REG_3D_ZAddress, dev->hasDepth?(dev->zOffset>>2):0UL);

	W32_WRITE(dev, REG_3D_AlphaSet, SiS_ALPHA_ALWAYS);

	W32_WRITE(dev, REG_3D_StencilSet, STENCIL_FORMAT_8|SiS_STENCIL_ALWAYS|0xFFUL);
	W32_WRITE(dev, REG_3D_StencilSet2, 0);
	W32_WRITE(dev, REG_3D_DstBlendMode, SiS_S_ONE|SiS_D_ZERO);

	/* clip rect: top/left in bits 13+, bottom/right in bits 12:0 */
	W32_WRITE(dev, REG_3D_ClipTopBottom, (unsigned long)(dev->height-1));
	W32_WRITE(dev, REG_3D_ClipLeftRight, (unsigned long)(dev->width-1));

	return HWSetDestination(dev);
}

/* Public API */
static const struct
{
	int w, h;
	unsigned short mode;
} gModes[]=
{
	{ 640,  480,  0x111 },
    { 800,  600,  0x114 },
    { 1024, 768,  0x117 },
    { 1280, 1024, 0x11A }
};

void SIS3DConfigDefaults(SIS3DConfig_t *cfg)
{
	cfg->width=640;
	cfg->height=480;
	cfg->doubleBuffer=1;
	cfg->presentMode=SIS3D_PRESENT_BLIT;
	cfg->vsync=1;
	cfg->useTurboQueue=1;
	cfg->syncEachTriangle=1;
	cfg->depthBuffer=1;
}

static void DeviceRelease(SIS3D_t *dev)
{
	if(dev->fbLinear)
		DPMIUnmapPhys(dev->fbLinear);

	if(dev->mmioLinear)
		DPMIUnmapPhys(dev->mmioLinear);

#ifdef __DJGPP__
	if(dev->linearSelector>0)
		__dpmi_free_ldt_descriptor(dev->linearSelector);
#endif

	free(dev);
}

SIS3D_t *SIS3DOpen(const SIS3DConfig_t *cfg)
{
	SIS3DConfig_t c;
	SIS3D_t *dev;
	int i, mi = -1;
	unsigned long need, avail, mapped, fbsize, surf_end;

	gErr[0]=0;

	if(cfg)
		c=*cfg;
	else
		SIS3DConfigDefaults(&c);

	for(i=0;i<(int)(sizeof(gModes)/sizeof(gModes[0]));i++)
	{
		if(gModes[i].w==c.width&&gModes[i].h==c.height)
			mi=i;
	}

	if(mi<0)
	{
		fail("unsupported resolution (use 640x480, 800x600, 1024x768, 1280x1024)");
		return NULL;
	}

	dev=(SIS3D_t *)calloc(1, sizeof(SIS3D_t));

	if(!dev)
	{
		fail("out of memory");
		return NULL;
	}

#ifdef __DJGPP__
	dev->linearSelector=DPMICreateLinearSelector();

	if(dev->linearSelector<0)
	{
		fail("could not create a full-range DPMI memory selector");
		DeviceRelease(dev);
		return NULL;
	}
#endif

	if(!PCIFindSIS630(dev))
	{
		DeviceRelease(dev);

		return NULL;
	}

	PCIEnableSetBars(dev);

	mapped=DPMIMapPhys(dev->mmioPhys, 0x10000UL);

	if(!mapped)
	{
		fail("DPMI physical mapping failed (try DOS/32A or PMODE/W)");
		DeviceRelease(dev);

		return NULL;
	}

	dev->mmioLinear=mapped;
#ifndef __DJGPP__
	dev->mmio=(volatile unsigned char *)mapped;
#endif

	if(!SISUnlockExtended())
	{
		fail("could not unlock SiS extended registers (SR05 != A1)");
		DeviceRelease(dev);
		return NULL;
	}

	dev->vramKB=DetectVRamKB();

	/* CPU access to video RAM (texture uploads): map up to 16MB of it */
	fbsize=dev->vramKB*1024UL;

	if(fbsize>16UL*1024UL*1024UL)
		fbsize=16UL*1024UL*1024UL;

	if(fbsize<4UL*1024UL*1024UL)
		fbsize=4UL*1024UL*1024UL;

	dev->fbLinear=DPMIMapPhys(dev->fbPhys, fbsize);

	if(!dev->fbLinear)
	{
		fail("DPMI mapping of the framebuffer failed (try DOS/32A or PMODE/W)");
		DeviceRelease(dev);

		return NULL;
	}

#ifndef __DJGPP__
	dev->fb=(volatile unsigned char *)dev->fbLinear;
#endif

	dev->width=c.width;
	dev->height=c.height;
	dev->vbeMode=gModes[mi].mode;
	dev->doubleBuffer=c.doubleBuffer?1:0;
	dev->hasDepth=c.depthBuffer?1:0;
	dev->presentMode=c.presentMode;
	dev->vsync=c.vsync;
	dev->useTQ=c.useTurboQueue;
	dev->syncTri=c.syncEachTriangle;
	dev->texenv=SIS3D_TEXENV_MODULATE;

	if(!VBESetMode(dev->vbeMode))
	{
		fail("VBE mode set failed (mode not offered by the video BIOS?)");
		DeviceRelease(dev);

		return NULL;
	}

	dev->modeSet=1;

	dev->pitch=VBRGetPitch();

	if(dev->pitch==0)
		dev->pitch=(unsigned)(dev->width*2);

	/* make sure the surfaces (and the Turbo Queue) fit in video RAM */
	need=(unsigned long)dev->pitch*(unsigned long)dev->height*((dev->doubleBuffer?2UL:1UL)+(dev->hasDepth?1UL:0UL));
	avail=dev->vramKB*1024UL;

	if(dev->useTQ&&dev->vramKB>=3072UL)
		avail-=TQ_SIZE_KB*1024UL;

	if(need>avail)
	{
		SetTextMode();
		dev->modeSet=0;

		fail("not enough video RAM for this resolution/buffering/depth");
		DeviceRelease(dev);

		return NULL;
	}

	dev->bufOffset[0]=0;
	dev->bufOffset[1]=dev->doubleBuffer?(unsigned long)dev->pitch*(unsigned long)dev->height:0;
	dev->dispIdx=0;
	dev->drawIdx=dev->doubleBuffer?1:0;
	dev->zOffset=(unsigned long)dev->pitch*(unsigned long)dev->height*(dev->doubleBuffer?2UL:1UL);
	/* "virtual Y" for the 2D engine: total rows of all surfaces */
	dev->virtY=(unsigned long)dev->height*((dev->doubleBuffer?2UL:1UL)+(dev->hasDepth?1UL:0UL));

	/* texture heap: everything after the surfaces, below the Turbo Queue and within the CPU-mapped window */
	surf_end=need;
	dev->heapStart=(surf_end+(TEX_ALIGN-1))&~(TEX_ALIGN-1);
	dev->heapEnd=avail<fbsize?avail:fbsize;
	dev->heapCur=dev->heapStart;

	/* the BIOS mode set may have re-locked the extended registers */
	SISUnlockExtended();
	EngineEnable();

	if(dev->useTQ)
		dev->tqOn=TurboQueueEnable(dev->vramKB);

	if(!SIS3DWaitIdle(dev)||!HWSetupState(dev))
	{
		SetTextMode();
		dev->modeSet=0;

		DeviceRelease(dev);

		return NULL;
	}

	return dev;
}

void SIS3DClose(SIS3D_t *dev)
{
	if(!dev)
		return;

	SIS3DWaitIdle(dev); /* ignore errors on the way out */

	if(dev->modeSet)
	{
		if(dev->doubleBuffer&&dev->presentMode==SIS3D_PRESENT_FLIP&&dev->dispIdx!=0)
			VBESetDisplayStart(0, 0, 0);

		SetTextMode();
	}

	DeviceRelease(dev);
}

void SIS3DGetInfo(const SIS3D_t *dev, SIS3DInfo_t *info)
{
	info->pciBus=dev->pciBus;
	info->pciDev=dev->pciDev;
	info->pciFunc=dev->pciFunc;
	info->fbPhys=dev->fbPhys;
	info->mmioPhys=dev->mmioPhys;
	info->vramKB=dev->vramKB;
	info->width=dev->width;
	info->height=dev->height;
	info->pitch=dev->pitch;
	info->doubleBuffer=dev->doubleBuffer;
	info->presentMode=dev->presentMode;
	info->turboQueue=dev->tqOn;
	info->depthBuffer=dev->hasDepth;
	info->textureMemFree=dev->heapEnd>dev->heapCur?dev->heapEnd-dev->heapCur:0UL;
}

/* 2D engine solid fill of one 16bpp surface (Mesa's color clear and
 * sis_clear_z_stencil_buffer): it runs in order with queued 3D work. */
static int FillSurface(SIS3D_t *dev, unsigned long offset, unsigned long pattern)
{
	if(!WaitQueue(dev, 10))
		return 0;

	W32_WRITE(dev, REG_SRC_PITCH, BLIT_DEPTH_16);
	W32_WRITE(dev, REG_DST_X_Y, 0);
	W32_WRITE(dev, REG_DST_ADDR, offset);
	W32_WRITE(dev, REG_DST_PITCH_HEIGHT, (dev->virtY<<16)|(unsigned long)dev->pitch);
	W32_WRITE(dev, REG_WIDTH_HEIGHT, ((unsigned long)dev->height<<16)|(unsigned long)dev->width);
	W32_WRITE(dev, REG_PATFG, pattern);
	W32_WRITE(dev, REG_BLIT_CMD, CMD_DIR_X_INC|CMD_DIR_Y_INC|CMD_ROP_PAT);
	W32_WRITE(dev, REG_CommandQueue, 0xFFFFFFFFUL);

	return 1;
}

int SIS3DClear(SIS3D_t *dev, int flags, unsigned long argb)
{
	if((flags&SIS3D_CLEAR_DEPTH)&&!dev->hasDepth)
		return fail("cannot clear depth: no depth buffer allocated");

	/* color */
	if((flags&SIS3D_CLEAR_COLOR)&&!FillSurface(dev, dev->bufOffset[dev->drawIdx], Pack565(argb)))
		return 0;

	/* depth */
	if((flags&SIS3D_CLEAR_DEPTH)&&!FillSurface(dev, dev->zOffset, 0xFFFFFFFFUL))
		return 0;

	return 1;
}

int SIS3DSetDepth(SIS3D_t *dev, int test, int write)
{
	if((test||write)&&!dev->hasDepth)
		return fail("no depth buffer allocated (SIS3DConfig_t.depthBuffer = 0)");

	if(test)
		dev->tEnable|=MASK_ZTestEnable;
	else
		dev->tEnable&=~MASK_ZTestEnable;
	if(write)
		dev->tEnable|=MASK_ZWriteEnable;
	else
		dev->tEnable&=~MASK_ZWriteEnable;

	return WriteTEnable(dev);
}

int SIS3DSetDepthFunc(SIS3D_t *dev, int func)
{
	static const unsigned long comp[8]=
	{
	    SiS_Z_COMP_NEVER,	/* SIS3D_DEPTH_NEVER */
	    SiS_Z_COMP_S_LT_B,	/* SIS3D_DEPTH_LESS */
	    SiS_Z_COMP_S_EQ_B,	/* SIS3D_DEPTH_EQUAL */
	    SiS_Z_COMP_S_LE_B,	/* SIS3D_DEPTH_LEQUAL */
	    SiS_Z_COMP_S_GT_B,	/* SIS3D_DEPTH_GREATER */
	    SiS_Z_COMP_S_NE_B,	/* SIS3D_DEPTH_NOTEQUAL */
	    SiS_Z_COMP_S_GE_B,	/* SIS3D_DEPTH_GEQUAL */
	    SiS_Z_COMP_ALWAYS	/* SIS3D_DEPTH_ALWAYS */
	};

	if(func<SIS3D_DEPTH_NEVER||func>SIS3D_DEPTH_ALWAYS)
		return fail("unknown depth function");

	if(!WaitQueue(dev, 2))
		return 0;

	dev->zSet=(dev->zSet&~MASK_ZTestMode)|comp[func];
	W32_WRITE(dev, REG_3D_ZSet, dev->zSet);

	return 1;
}

int SIS3DTriangle(SIS3D_t *dev, const SIS3DVertex_t *a, const SIS3DVertex_t *b, const SIS3DVertex_t *c)
{
	const SIS3DVertex_t *v[3];
	int i;

	v[0]=a;
	v[1]=b;
	v[2]=c;

	/* prim-set + 3 * (X,Y,Z,W,U,V,ARGB) + 2 for end-of-primitive */
	if(!WaitQueue(dev, 40))
		return 0;

	W32_WRITE(dev, REG_3D_PrimitiveSet, OP_3D_TRIANGLE_DRAW|OP_3D_FIRE_TSARGBc|SHADE_GOURAUD|OP_3D_Texture1FromB|OP_3D_TextureBumpFromC);

	for(i=0;i<3;i++)
	{
		unsigned long o=(unsigned long)i*VERTEX_STRIDE;

		MMIOWriteFloat(dev, REG_3D_TSXa+o, v[i]->x);
		MMIOWriteFloat(dev, REG_3D_TSYa+o, v[i]->y);
		MMIOWriteFloat(dev, REG_3D_TSZa+o, v[i]->z);
		MMIOWriteFloat(dev, REG_3D_TSWGa+o, v[i]->w);
		MMIOWriteFloat(dev, REG_3D_TSUAa+o, v[i]->u);
		MMIOWriteFloat(dev, REG_3D_TSVAa+o, v[i]->v);

		/* writing ARGB of vertex C (i == 2) fires the engine */
		W32_WRITE(dev, REG_3D_TSARGBa+o, v[i]->color);
	}

	MMIOWrite8(dev, REG_3D_EndPrimitiveList, 0xFF);
	W32_WRITE(dev, REG_3D_Stipple0, 0xFFFFFFFFUL);

	if(dev->syncTri&&!SIS3DWaitIdle(dev))
		return 0;

	return 1;
}

/* Textures */

/* SiS stores the pitch power-of-two factor separately. */
static unsigned TexturePitchEncode(unsigned bytePitch)
{
	unsigned shift=0;

	while((bytePitch&1)==0&&shift<16)
	{
		bytePitch>>=1;
		shift++;
	}

	return bytePitch|(shift<<9);
}

static int Log2Exact(int n)
{
	int l=0;

	if(n<1||(n&(n-1))!=0)
		return -1;

	while((1<<l)<n)
		l++;

	return l;
}

int SIS3DTextureCreate(SIS3D_t *dev, SIS3DTexture_t *tex, int width, int height, int format, const void *pixels)
{
	int lw=Log2Exact(width), lh=Log2Exact(height);
	unsigned long bpp, hwfmt, bytes, off;

	if(lw<0||lh<0||width>TEX_MAX_SIZE||height>TEX_MAX_SIZE)
		return fail("texture size must be a power of two, 1..1024");

	switch(format)
	{
		case SIS3D_TEX_ARGB8888:
			bpp=4;
			hwfmt=TEXEL_ARGB_8888_32;
			break;

		case SIS3D_TEX_RGB565:
			bpp=2;
			hwfmt=TEXEL_RGB_565_16;
			break;

		default:
			return fail("unknown texture format");
	}

	bytes=(unsigned long)width*(unsigned long)height*bpp;
	off=(dev->heapCur+(TEX_ALIGN-1))&~(TEX_ALIGN-1);

	if(off>dev->heapEnd||bytes>dev->heapEnd-off)
		return fail("not enough video RAM for this texture");

	/* CPU is about to write video RAM */
	if(!SIS3DWaitIdle(dev))
		return 0;

	dev->heapCur=off+bytes;
	tex->offset=off;
	tex->width=width;
	tex->height=height;
	tex->format=format;
	tex->setBits=hwfmt|MASK_TextureWrapU|MASK_TextureWrapV|((unsigned long)lw<<4)|(unsigned long)lh;
	tex->pitchBits=(unsigned long)TexturePitchEncode((unsigned)width*bpp)<<16;

	if(pixels)
	{
#ifdef __DJGPP__
		FBWrite(dev, off, pixels, bytes);
#else
		unsigned long i;

		if(bpp==4)
		{
			volatile unsigned long *dst=(volatile unsigned long *)(dev->fb+off);
			const unsigned long *src=(const unsigned long *)pixels;

			for(i=0;i<bytes/4UL;i++)
				dst[i]=src[i];
		}
		else
		{
			volatile unsigned short *dst=(volatile unsigned short *)(dev->fb+off);
			const unsigned short *src=(const unsigned short *)pixels;

			for(i=0;i<bytes/2UL;i++)
				dst[i]=src[i];
		}
#endif
	}

	return 1;
}

volatile void *SIS3DTexturePixels(const SIS3D_t *dev, const SIS3DTexture_t *tex)
{
#ifdef __DJGPP__
	(void)dev;
	(void)tex;
	fail("direct texture pointers are unavailable under DJGPP");
	return NULL;
#else
	return (volatile void *)(dev->fb+tex->offset);
#endif
}

/* Clears texture cache */
int SIS3DTextureInvalidate(SIS3D_t *dev)
{
	if(!WaitQueue(dev, 4))
		return 0;

	W32_WRITE(dev, REG_3D_TEnable, dev->tEnable|MASK_TextureCacheClear);
	W32_WRITE(dev, REG_3D_TEnable, dev->tEnable);

	return 1;
}

void SIS3DTexturesReset(SIS3D_t *dev)
{
	SIS3DSetTexture(dev, NULL);

	dev->heapCur=dev->heapStart;
}

int SIS3DSetTexture(SIS3D_t *dev, const SIS3DTexture_t *tex)
{
	unsigned long color0, alpha0;

	if(!tex)
	{
		dev->tEnable&=~(MASK_TextureEnable|TEXTURE_NUM_USED_1);
		dev->curTex=NULL;

		return WriteTEnable(dev);
	}

	if(!SIS3DWaitIdle(dev)) /* don't change textures under a triangle */
		return 0;

	if(!WaitQueue(dev, 24))
		return 0;

	dev->tEnable|=MASK_TextureEnable|TEXTURE_NUM_USED_1;
	W32_WRITE(dev, REG_3D_TEnable, dev->tEnable|MASK_TextureCacheClear);
	W32_WRITE(dev, REG_3D_TEnable, dev->tEnable);

	W32_WRITE(dev, REG_3D_TextureSet, tex->setBits);
	W32_WRITE(dev, REG_3D_TextureMip, TEXTURE_FILTER_LINEAR);
	W32_WRITE(dev, REG_3D_TextureAddress0, tex->offset);
	W32_WRITE(dev, REG_3D_TexturePitch0, tex->pitchBits);

	/* Texture environment.
	 * Stage 0 combines the interpolated vertex color (Cf/Af) with the texel (Cs/As);
	 * stage 1 passes the result through. */
	if(dev->texenv==SIS3D_TEXENV_MODULATE)
	{
		color0=STAGE0_C_CFCS; /* Cf * Cs */
		alpha0=STAGE0_A_AFAS; /* Af * As */
	}
	else
	{
		color0=STAGE0_C_CS; /* Cs */
		alpha0=STAGE0_A_AS; /* As */
	}

	W32_WRITE(dev, REG_3D_TextureColorBlendSet0, color0);
	W32_WRITE(dev, REG_3D_TextureAlphaBlendSet0, alpha0);
	W32_WRITE(dev, REG_3D_TextureBlendFactor, 0);
	W32_WRITE(dev, REG_3D_TextureColorBlendSet1, STAGE1_C_CF);
	W32_WRITE(dev, REG_3D_TextureAlphaBlendSet1, STAGE1_A_AF);

	W32_WRITE(dev, REG_3D_TEnable, dev->tEnable);

	dev->curTex=tex;

	return 1;
}

int SIS3DSetTextureEnv(SIS3D_t *dev, int env)
{
	if(env!=SIS3D_TEXENV_MODULATE&&env!=SIS3D_TEXENV_REPLACE)
		return fail("unknown texture environment");

	dev->texenv=env;

	if(dev->curTex)
		return SIS3DSetTexture(dev, dev->curTex);

	return 1;
}

int SIS3DPresent(SIS3D_t *dev)
{
	int y;

	/* frame fully rendered */
	if(!SIS3DWaitIdle(dev))
		return 0;

	if(!dev->doubleBuffer)
		return 1;

	if(dev->presentMode==SIS3D_PRESENT_FLIP)
	{
		y=dev->drawIdx*dev->height;

		if(VBESetDisplayStart(0, y, dev->vsync))
		{
			dev->dispIdx=dev->drawIdx;
			dev->drawIdx^=1;

			return HWSetDestination(dev);
		}

		/* BIOS refused to scroll: fall back to blitting from now on */
		dev->presentMode=SIS3D_PRESENT_BLIT;
	}

	if(dev->vsync)
		WaitVBlank();

	return BlitDrawDisplay(dev);
}
