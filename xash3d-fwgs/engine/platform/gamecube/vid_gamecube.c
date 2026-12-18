/*
vid_gamecube.c - Nintendo GameCube VI/GX software framebuffer blitter
Copyright (C) 2026 Xash3D FWGS contributors

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.
*/

#include "platform/platform.h"
#if XASH_VIDEO == VIDEO_GAMECUBE

#include "input.h"
#include "client.h"
#include "vid_common.h"
#include "platform_gamecube.h"
#include "gc_perf.h"

#include <gccore.h>
#include <ogc/lwp_watchdog.h>
#include <malloc.h>
#include <string.h>

#define GC_GX_FIFO_SIZE ( 64 * 1024 )

static vidmode_t gc_vidmodes[] = {
	{ "320x240", 320, 240 },
	{ "400x300", 400, 300 },
	{ "512x384", 512, 384 },
	{ "640x480", 640, 480 },
};

static GXRModeObj *gc_rmode = NULL;
// The preferred mode, but with the XFB only as wide as the software renderer's
// default output (400 px): the VI scaler stretches it to the full line width,
// so the picture is the same and the XFB shrinks from 600 KB to 375 KB.
#define GC_XFB_WIDTH DEFAULT_MODE_WIDTH
static GXRModeObj gc_mode;
// One XFB only (saves 600 KB of MEM1): the EFB->XFB copy starts right after
// vsync and runs far faster than VI scanout, so it stays ahead of the beam.
static void *gc_xfb = NULL;
static qboolean gc_vi_inited = false;
static qboolean gc_gx_inited = false;

static void *gc_gx_fifo = NULL;
static GXTexObj gc_texobj;
// ref_soft blits linear RGB565 here; SW_UnlockBuffer re-tiles it in place
static u16 *gc_sw_buf = NULL;
static u16 gc_sw_band[4 * 640] ATTRIBUTE_ALIGN( 32 );
static int gc_sw_w = 0;
static int gc_sw_h = 0;
static size_t gc_sw_bufbytes = 0;
static qboolean gc_vsync = true;

/*
Frame pacing without a second XFB: the CPU never waits for vsync. When a frame
is finished in the EFB, the VI retrace interrupt copies it to the XFB at the
next vblank (the copy outruns the beam, so no tearing). A frame that takes
18-20 ms is shown at the next retrace (~50 fps) instead of waiting for the one
after it (a hard 30 fps lock). Only when the CPU is faster than 60 Hz does the
next present wait, for the copy of the previous frame.
*/
static volatile qboolean gc_copy_pending = false;
static qboolean gc_retrace_hooked = false;
// warm reload: keep the picture on the TV (the LOADING banner the old boot left in
// the XFB) from the reboot until the new level is on screen
static qboolean gc_hold_black = false;
static qboolean gc_xfb_kept = false; // this boot kept showing the previous boot's XFB
static u32 gc_hold_xfb = 0; // physical-cached address of that XFB, from the handoff

static void GC_RetraceCopy( u32 retrace_count )
{
	(void)retrace_count;
	if( !gc_copy_pending )
		return;
	GX_CopyDisp( gc_xfb, GX_TRUE );
	GX_Flush();
	gc_copy_pending = false;
}

void GC_Video_HoldBlack( qboolean hold )
{
	if( !hold && gc_hold_black )
		SYS_Report( "[GC] warm reload: releasing held picture (previous boot's XFB %s)\n", gc_xfb_kept ? "kept on screen through the reboot" : "was lost: showed black" );
	gc_hold_black = hold;
	if( !hold && gc_vi_inited )
	{
		VIDEO_SetBlack( FALSE );
		VIDEO_Flush();
	}
}

void GC_Video_SetHeldXFB( u32 addr )
{
	gc_hold_xfb = addr;
}

u32 GC_Video_XFBAddr( void )
{
	return gc_xfb ? (u32)MEM_K1_TO_K0( gc_xfb ) : 0;
}

qboolean GC_Video_IsHeldBlack( void )
{
	return gc_hold_black;
}

// before a warm reload: no GX from the retrace interrupt any more
void GC_Video_Quiesce( void )
{
	VIDEO_SetPostRetraceCallback( NULL );
	gc_retrace_hooked = false;
	gc_copy_pending = false;
}

void GC_Video_EarlyInit( void )
{
	u32 fb_size;

	if( gc_vi_inited )
		return;

	gc_vi_inited = true;
	VIDEO_Init();
	gc_mode = *VIDEO_GetPreferredMode( NULL );
	if( GC_XFB_WIDTH < gc_mode.fbWidth && ( GC_XFB_WIDTH % 16 ) == 0 )
		gc_mode.fbWidth = GC_XFB_WIDTH;
	gc_rmode = &gc_mode;

	// The XFB lives at a fixed spot at the very top of MEM1, carved off Arena1 before
	// the heap can grow there: the heap never touches it, so after a warm reload the
	// new boot finds the LOADING picture the old one left and keeps scanning it out.
	fb_size = VIDEO_GetFrameBufferSize( gc_rmode );
	{
		u32 top = ((u32)(uintptr_t)SYS_GetArena1Hi() - (( fb_size + 31U ) & ~31U )) & ~31U;
		SYS_SetArena1Hi((void *)(uintptr_t)top );
		gc_xfb = MEM_K0_TO_K1( top );
	}

	// Clear the XFB with YUY2 black (0x00800080) so initial output is not green,
	// unless it still shows the previous boot's LOADING picture
	gc_xfb_kept = gc_hold_black && gc_hold_xfb == GC_Video_XFBAddr( );
	if( !gc_xfb_kept )
	{
		u32 *p = (u32 *)gc_xfb;
		u32 words = fb_size >> 2;
		for( u32 i = 0; i < words; i++ )
			p[i] = 0x00800080U;
	}

	VIDEO_Configure( gc_rmode );
	VIDEO_SetNextFramebuffer( gc_xfb );
	VIDEO_SetBlack( FALSE );
	VIDEO_Flush();
	VIDEO_WaitVSync();
	if( gc_rmode->viTVMode & VI_NON_INTERLACE )
		VIDEO_WaitVSync();
}

GXRModeObj *GC_Video_GetRMode( void )
{
	return gc_rmode;
}

void *GC_Video_GetXFB( int idx )
{
	(void)idx;
	return gc_xfb;
}

static void GC_GX_Setup( void )
{
	GXColor bg = { 0, 0, 0, 0xff };
	Mtx44 perspective;
	Mtx modelview;
	f32 yscale;
	u32 xfb_height;

	if( !gc_vi_inited )
		GC_Video_EarlyInit();

	if( !gc_gx_fifo )
	{
		gc_gx_fifo = memalign( 32, GC_GX_FIFO_SIZE );
		memset( gc_gx_fifo, 0, GC_GX_FIFO_SIZE );
	}

	if( !gc_gx_inited )
	{
		GX_Init( gc_gx_fifo, GC_GX_FIFO_SIZE );
		gc_gx_inited = true;
	}

	GX_SetCopyClear( bg, 0x00ffffff );
	GX_SetViewport( 0, 0, gc_rmode->fbWidth, gc_rmode->efbHeight, 0, 1 );
	yscale = GX_GetYScaleFactor( gc_rmode->efbHeight, gc_rmode->xfbHeight );
	xfb_height = GX_SetDispCopyYScale( yscale );
	GX_SetScissor( 0, 0, gc_rmode->fbWidth, gc_rmode->efbHeight );
	GX_SetDispCopySrc( 0, 0, gc_rmode->fbWidth, gc_rmode->efbHeight );
	GX_SetDispCopyDst( gc_rmode->fbWidth, xfb_height );
	GX_SetCopyFilter( gc_rmode->aa, gc_rmode->sample_pattern, GX_TRUE, gc_rmode->vfilter );
	GX_SetFieldMode( gc_rmode->field_rendering,
		(( gc_rmode->viHeight == 2 * gc_rmode->xfbHeight ) ? GX_ENABLE : GX_DISABLE ));

	if( gc_rmode->aa )
		GX_SetPixelFmt( GX_PF_RGB565_Z16, GX_ZC_LINEAR );
	else
		GX_SetPixelFmt( GX_PF_RGB8_Z24, GX_ZC_LINEAR );

	GX_SetZMode( GX_FALSE, GX_ALWAYS, GX_FALSE );
	GX_SetColorUpdate( GX_TRUE );
	GX_SetCullMode( GX_CULL_NONE );
	// No gamma on the EFB->XFB copy: curving after RGB565 quantization magnifies the
	// unequal 5/6/5 dark steps into red/green blotches. Brightness is applied before
	// quantization instead (texgamma in r_image.c, lightgamma in r_surf.c/r_studio.c).
	GX_SetDispCopyGamma( GX_GM_1_0 );

	GX_ClearVtxDesc();
	GX_SetVtxDesc( GX_VA_POS, GX_DIRECT );
	GX_SetVtxDesc( GX_VA_TEX0, GX_DIRECT );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_POS, GX_POS_XY, GX_F32, 0 );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_TEX0, GX_TEX_ST, GX_F32, 0 );

	// texture-only pipeline: no lighting channels, one texgen, TEV passes texel through
	GX_SetNumChans( 0 );
	GX_SetNumTexGens( 1 );
	GX_SetNumTevStages( 1 );
	GX_SetTevOrder( GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLORNULL );
	GX_SetTevOp( GX_TEVSTAGE0, GX_REPLACE );
	GX_SetTexCoordGen( GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY );
	GX_SetBlendMode( GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR );
	GX_SetAlphaUpdate( GX_FALSE );
	GX_SetAlphaCompare( GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0 );

	// 2D orthographic projection in EFB pixel space
	guOrtho( perspective, 0.0f, (f32)gc_rmode->efbHeight, 0.0f, (f32)gc_rmode->fbWidth, 0.0f, 300.0f );
	GX_LoadProjectionMtx( perspective, GX_ORTHOGRAPHIC );

	// explicit modelview: push the z=0 quad off the near plane so it is never clipped
	guMtxIdentity( modelview );
	guMtxTransApply( modelview, modelview, 0.0f, 0.0f, -50.0f );
	GX_LoadPosMtxImm( modelview, GX_PNMTX0 );
	GX_SetCurrentMtx( GX_PNMTX0 );

	GX_InvalidateTexAll();
}

static void GC_PickModeSize( int req_w, int req_h, int *out_w, int *out_h )
{
	if( req_w <= 0 || req_h <= 0 )
	{
		*out_w = DEFAULT_MODE_WIDTH;
		*out_h = DEFAULT_MODE_HEIGHT;
		return;
	}

	for( size_t i = 0; i < ARRAYSIZE( gc_vidmodes ); i++ )
	{
		if( req_w == gc_vidmodes[i].width && req_h == gc_vidmodes[i].height )
		{
			*out_w = gc_vidmodes[i].width;
			*out_h = gc_vidmodes[i].height;
			return;
		}
	}

	// Clamp to Flipper-friendly 4x4 tile multiples
	req_w = bound( 320, req_w, 640 ) & ~3;
	req_h = bound( 240, req_h, 480 ) & ~3;
	*out_w = req_w;
	*out_h = req_h;
}

void Platform_Minimize_f( void )
{
	// Console video is always fullscreen
}

void GL_SwapBuffers( void )
{
	// Software renderer presents via SW_UnlockBuffer
}

qboolean R_Init_Video( ref_graphic_apis_t type )
{
	if( type != REF_SOFTWARE )
		return false;

	glw_state.software = true;
	GC_GX_Setup();

	if( !VID_SetMode( ))
		return false;

	host.renderinfo_changed = false;
	return true;
}

void R_Free_Video( void )
{
	if( gc_sw_buf )
	{
		free( gc_sw_buf );
		gc_sw_buf = NULL;
	}

	gc_sw_w = 0;
	gc_sw_h = 0;
	gc_sw_bufbytes = 0;

	if( ref.dllFuncs.GL_ClearExtensions )
		ref.dllFuncs.GL_ClearExtensions();
}

qboolean VID_SetMode( void )
{
	int w = (int)window_width.value;
	int h = (int)window_height.value;

	if( w <= 0 || h <= 0 )
	{
		w = DEFAULT_MODE_WIDTH;
		h = DEFAULT_MODE_HEIGHT;
	}

	return R_ChangeDisplaySettings( w, h, WINDOW_MODE_FULLSCREEN ) == rserr_ok;
}

rserr_t R_ChangeDisplaySettings( int width, int height, window_mode_t window_mode )
{
	int w, h;
	int render_w, render_h;
	(void)window_mode;

	GC_PickModeSize( width, height, &w, &h );
	render_w = w;
	render_h = h;

	Con_Reportf( "%s: setting GameCube software mode %dx%d (VI %dx%d)\n",
		__func__, w, h, gc_rmode ? gc_rmode->fbWidth : 640, gc_rmode ? gc_rmode->xfbHeight : 480 );

	refState.window_mode = WINDOW_MODE_FULLSCREEN;
	VID_SetDisplayTransform( &render_w, &render_h );
	R_SaveVideoMode( w, h, render_w, render_h, false );

	return rserr_ok;
}

int GL_SetAttribute( int attr, int val )
{
	(void)attr;
	(void)val;
	return 0;
}

int GL_GetAttribute( int attr, int *val )
{
	(void)attr;
	if( val )
		*val = 0;
	return 0;
}

int R_MaxVideoModes( void )
{
	return (int)ARRAYSIZE( gc_vidmodes );
}

vidmode_t *R_GetVideoMode( int num )
{
	if( num < 0 || num >= (int)ARRAYSIZE( gc_vidmodes ))
		return NULL;
	return &gc_vidmodes[num];
}

void *GL_GetProcAddress( const char *name )
{
	(void)name;
	return NULL;
}

void GL_UpdateSwapInterval( void )
{
	if( FBitSet( gl_vsync.flags, FCVAR_CHANGED ))
	{
		ClearBits( gl_vsync.flags, FCVAR_CHANGED );
		gc_vsync = ( gl_vsync.value != 0.0f );
	}
}

qboolean SW_CreateBuffer( int width, int height, uint *stride, uint *bpp, uint *r, uint *g, uint *b )
{
	int aligned_w = bound( 4, width & ~3, 640 );
	int aligned_h = bound( 4, height & ~3, 480 );
	size_t bytes = (size_t)aligned_w * (size_t)aligned_h * sizeof( u16 );

	if( gc_sw_w != aligned_w || gc_sw_h != aligned_h || !gc_sw_buf )
	{
		free( gc_sw_buf );

		gc_sw_buf = (u16 *)memalign( 32, bytes );
		if( !gc_sw_buf )
			return false;

		memset( gc_sw_buf, 0, bytes );
		gc_sw_w = aligned_w;
		gc_sw_h = aligned_h;
		gc_sw_bufbytes = bytes;

		GX_InitTexObj( &gc_texobj, gc_sw_buf, (u16)aligned_w, (u16)aligned_h,
			GX_TF_RGB565, GX_CLAMP, GX_CLAMP, GX_FALSE );
		GX_InitTexObjFilterMode( &gc_texobj, GX_LINEAR, GX_LINEAR );
	}

	*stride = (uint)aligned_w;
	*bpp    = 2;
	*r      = 31U << 11;
	*g      = 63U << 5;
	*b      = 31U;

	return true;
}

void *SW_LockBuffer( void )
{
	return gc_sw_buf;
}

static void GC_PresentTiled( void )
{
	GX_InvalidateTexAll();
	GX_LoadTexObj( &gc_texobj, GX_TEXMAP0 );
	GX_SetViewport( 0, 0, gc_rmode->fbWidth, gc_rmode->efbHeight, 0, 1 );

	GX_Begin( GX_QUADS, GX_VTXFMT0, 4 );
		GX_Position2f32( 0.0f, 0.0f );
		GX_TexCoord2f32( 0.0f, 0.0f );
		GX_Position2f32( (f32)gc_rmode->fbWidth, 0.0f );
		GX_TexCoord2f32( 1.0f, 0.0f );
		GX_Position2f32( (f32)gc_rmode->fbWidth, (f32)gc_rmode->efbHeight );
		GX_TexCoord2f32( 1.0f, 1.0f );
		GX_Position2f32( 0.0f, (f32)gc_rmode->efbHeight );
		GX_TexCoord2f32( 0.0f, 1.0f );
	GX_End();

	// finish the quad in the EFB, then copy EFB -> XFB (clearing the EFB) right after
	// vsync so the single XFB is rewritten ahead of the VI beam
	GX_SetZMode( GX_FALSE, GX_ALWAYS, GX_FALSE );
	GX_SetColorUpdate( GX_TRUE );
	GX_DrawDone(); // quad finished: the texture (gc_sw_buf) is free for the next frame
	if( gc_vsync )
	{
		if( !gc_retrace_hooked )
		{
			VIDEO_SetPostRetraceCallback( GC_RetraceCopy );
			gc_retrace_hooked = true;
		}
		gc_copy_pending = true; // copied to the XFB by the next retrace
	}
	else
	{
		GX_CopyDisp( gc_xfb, GX_TRUE );
		GX_DrawDone();
	}
}

static inline u16 *GC_TiledTexel( int x, int y );

// signature of the frame last sent to the screen: tells whether gc_sw_buf (which the
// renderer also draws into) still holds it at a warm reload
static u32 gc_shown_sig;
static qboolean gc_shown_valid;

static u32 GC_TilesSig( void )
{
	const u32 *p = (const u32 *)gc_sw_buf;
	const size_t n = gc_sw_bufbytes / 4;
	u32 sig = 0x9E3779B9U;

	for( size_t i = 0; i < n; i += 61 )
		sig = (( sig << 5 ) | ( sig >> 27 )) ^ p[i];
	return sig;
}

/*
Warm reload: write the picture on screen into the XFB's RAM with the CPU.
On hardware the EFB copy already put it there. Dolphin (default "store XFB copies to
texture only") keeps it in its texture cache instead and fills that RAM with purple;
when that cache entry goes during the reboot, the purple RAM was shown for the whole
load. Converting the last frame (still in gc_sw_buf as RGB565 tiles) makes the RAM
match the screen on both.
*/
void GC_Video_WriteShownToXFB( void )
{
	const int sw = gc_sw_w, sh = gc_sw_h;
	int xw, xh;
	u32 *dst;

	if( !gc_gx_inited || !gc_sw_buf || !gc_xfb || !gc_rmode || !gc_shown_valid )
		return;

	// let the last EFB -> XFB copy land first, so it cannot overwrite this one
	while( gc_copy_pending )
		VIDEO_WaitVSync();
	GX_DrawDone();

	if( GC_TilesSig( ) != gc_shown_sig )
	{
		SYS_Report( "[GC] warm reload: frame buffer reused since the last present, XFB RAM not rewritten\n" );
		return;
	}

	xw = gc_rmode->fbWidth & ~1;
	xh = gc_rmode->xfbHeight;
	dst = (u32 *)MEM_K1_TO_K0( gc_xfb );
	for( int y = 0; y < xh; y++ )
	{
		const int ty = y * sh / xh;
		u32 *row = dst + (size_t)y * ( gc_rmode->fbWidth >> 1 );

		for( int x = 0; x < xw; x += 2 )
		{
			const u16 c0 = *GC_TiledTexel( x * sw / xw, ty );
			const u16 c1 = *GC_TiledTexel(( x + 1 ) * sw / xw, ty );
			const int r0 = (( c0 >> 11 ) & 31 ) * 255 / 31, g0 = (( c0 >> 5 ) & 63 ) * 255 / 63, b0 = ( c0 & 31 ) * 255 / 31;
			const int r1 = (( c1 >> 11 ) & 31 ) * 255 / 31, g1 = (( c1 >> 5 ) & 63 ) * 255 / 63, b1 = ( c1 & 31 ) * 255 / 31;
			const int r = r0 + r1, g = g0 + g1, b = b0 + b1; // pair sums for chroma
			const u32 y0 = (u32)((( 66 * r0 + 129 * g0 + 25 * b0 + 128 ) >> 8 ) + 16 );
			const u32 y1 = (u32)((( 66 * r1 + 129 * g1 + 25 * b1 + 128 ) >> 8 ) + 16 );
			const u32 u = (u32)((( -38 * r - 74 * g + 112 * b + 256 ) >> 9 ) + 128 );
			const u32 v = (u32)((( 112 * r - 94 * g - 18 * b + 256 ) >> 9 ) + 128 );

			row[x >> 1] = ( y0 << 24 ) | ( u << 16 ) | ( y1 << 8 ) | v;
		}
	}
	DCFlushRange( dst, (u32)gc_rmode->fbWidth * (u32)xh * 2U );
	SYS_Report( "[GC] warm reload: picture on screen written to XFB RAM\n" );
}

void SW_UnlockBuffer( void )
{
	static qboolean first_frame_logged = false;
	const int w = gc_sw_w;
	const int h = gc_sw_h;
	u16 *dst;

	if( !gc_gx_inited || !gc_sw_buf )
		return;

	// warm reload: the TV keeps showing LOADING until the new level is ready
	if( gc_hold_black )
		return;

	const u64 gcp_t0 = gettime();
	u64 gcp_wait = 0;

	// Swizzle linear big-endian RGB565 scanlines into 4x4 GameCube GX_TF_RGB565 tiles.
	// A band of 4 scanlines occupies exactly the bytes of its w/4 tiles, so each band
	// is copied aside and re-tiled in place: no second full-size buffer needed.
	dst = gc_sw_buf;
	for( int by = 0; by < h; by += 4 )
	{
		const u16 *row0 = gc_sw_band;
		const u16 *row1 = row0 + w;
		const u16 *row2 = row1 + w;
		const u16 *row3 = row2 + w;

		memcpy( gc_sw_band, gc_sw_buf + (size_t)by * w, (size_t)w * 4 * sizeof( u16 ));

		for( int bx = 0; bx < w; bx += 4 )
		{
			dst[0]  = row0[0]; dst[1]  = row0[1]; dst[2]  = row0[2]; dst[3]  = row0[3];
			dst[4]  = row1[0]; dst[5]  = row1[1]; dst[6]  = row1[2]; dst[7]  = row1[3];
			dst[8]  = row2[0]; dst[9]  = row2[1]; dst[10] = row2[2]; dst[11] = row2[3];
			dst[12] = row3[0]; dst[13] = row3[1]; dst[14] = row3[2]; dst[15] = row3[3];
			row0 += 4;
			row1 += 4;
			row2 += 4;
			row3 += 4;
			dst  += 16;
		}
	}

	DCFlushRange( gc_sw_buf, (u32)gc_sw_bufbytes );
	gc_shown_sig = GC_TilesSig( );
	gc_shown_valid = true;

	// the EFB still holds the previous frame until the retrace has copied it
	{
		const u64 w0 = gettime();
		while( gc_copy_pending )
			VIDEO_WaitVSync();
		gcp_wait = gettime() - w0;
	}

	GC_PresentTiled();
	GC_Perf_Add( GCP_VSYNC, ticks_to_microsecs( gcp_wait ) * 1e-6 );
	GC_Perf_Add( GCP_PRESENT, ticks_to_microsecs( gettime() - gcp_t0 - gcp_wait ) * 1e-6 );

	if( !first_frame_logged )
	{
		VIDEO_SetNextFramebuffer( gc_xfb );
		VIDEO_SetBlack( gc_hold_black ? TRUE : FALSE );
		VIDEO_Flush();
	}

	if( !first_frame_logged )
	{
		first_frame_logged = true;
		SYS_Report( "[GC] First GX frame presented (%dx%d -> XFB %dx%d)!\n",
			w, h, gc_rmode ? gc_rmode->fbWidth : 640, gc_rmode ? gc_rmode->xfbHeight : 480 );
	}

}

ref_window_type_t R_GetWindowHandle( void **handle, ref_window_type_t type )
{
	(void)handle;
	(void)type;
	return REF_WINDOW_TYPE_NULL;
}

void VID_Info_f( void )
{
	Con_Printf( "Video: " S_GREEN "GameCube GX (RGB565 -> YUY2 XFB)" S_DEFAULT "\n" );
	Con_Printf( "Render size: " S_GREEN "%dx%d" S_DEFAULT "\n", gc_sw_w, gc_sw_h );
	if( gc_rmode )
	{
		Con_Printf( "VI mode: " S_GREEN "%dx%d (XFB %dx%d)" S_DEFAULT "\n",
			gc_rmode->fbWidth, gc_rmode->efbHeight, gc_rmode->fbWidth, gc_rmode->xfbHeight );
	}
}

platform_orientation_t Platform_GetDisplayOrientation( void )
{
	return ORIENTATION_LANDSCAPE;
}

#endif // XASH_VIDEO == VIDEO_GAMECUBE

/*
Fatal errors on real hardware used to go only to OSReport, and the following exit()
jumped straight back to the loader (Swiss), which looks like a silent crash and
reboot. Print the message on the TV with libogc's text console in the existing XFB
and wait for A/Start or RESET before returning.
*/
// 5x7 glyphs for the LOADING banner (bit 4 = leftmost column)
static const u8 gc_loading_glyphs[][7] =
{
	{ 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F }, // L
	{ 0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E }, // O
	{ 0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 }, // A
	{ 0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E }, // D
	{ 0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E }, // I
	{ 0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11 }, // N
	{ 0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F }, // G
	{ 0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C }, // .
};

static inline u16 *GC_TiledTexel( int x, int y )
{
	return gc_sw_buf + ((( y >> 2 ) * ( gc_sw_w >> 2 ) + ( x >> 2 )) << 4 ) + (( y & 3 ) << 2 ) + ( x & 3 );
}

/*
Warm reload: put a centred LOADING... banner over the last frame and get it into the
XFB. gc_sw_buf still holds that frame as GX tiles (SW_UnlockBuffer re-tiles in place),
so the banner is drawn into the tiles and the quad presented once more. The XFB sits
outside the heap (GC_Video_EarlyInit), so the TV keeps showing this picture through
the reboot until the new level's first frame.
*/
void GC_Video_ShowLoading( void )
{
	static const u8 text[] = { 0, 1, 2, 3, 4, 5, 6, 7, 7, 7 }; // L O A D I N G . . .
	const int scale = 3, adv = 6 * scale;
	const int tw = (int)sizeof( text ) * adv - scale, th = 7 * scale;
	const int w = gc_sw_w, h = gc_sw_h;
	int x0, y0, by0, by1;

	if( !gc_gx_inited || !gc_sw_buf || !gc_vi_inited || w < tw + 8 || h < th + 16 )
		return;

	// the previous frame must be in the XFB before its texture is touched
	while( gc_copy_pending )
		VIDEO_WaitVSync();

	x0 = ( w - tw ) / 2;
	y0 = ( h - th ) / 2;
	by0 = ( y0 - 8 ) & ~3;
	by1 = ( y0 + th + 8 + 3 ) & ~3;

	// dark band behind the text: each 565 channel at a quarter
	for( int y = by0; y < by1; y++ )
		for( int x = 0; x < w; x++ )
		{
			u16 *p = GC_TiledTexel( x, y );
			*p = ( *p >> 2 ) & 0x39E7;
		}

	for( int c = 0; c < (int)sizeof( text ); c++ )
		for( int gy = 0; gy < 7; gy++ )
			for( int gx = 0; gx < 5; gx++ )
			{
				if( !( gc_loading_glyphs[text[c]][gy] & ( 0x10 >> gx )))
					continue;
				for( int sy = 0; sy < scale; sy++ )
					for( int sx = 0; sx < scale; sx++ )
						*GC_TiledTexel( x0 + c * adv + gx * scale + sx, y0 + gy * scale + sy ) = 0xFFFF;
			}

	DCFlushRange( gc_sw_buf, (u32)gc_sw_bufbytes );
	GC_PresentTiled();
	if( gc_vsync )
	{
		while( gc_copy_pending )
			VIDEO_WaitVSync();
	}
	VIDEO_SetNextFramebuffer( gc_xfb );
	VIDEO_SetBlack( FALSE );
	VIDEO_Flush();
	VIDEO_WaitVSync(); // scanned out at least once
	VIDEO_WaitVSync();
	SYS_Report( "[GC] warm reload: LOADING banner on screen (XFB %08x)\n", (unsigned)GC_Video_XFBAddr( ));
}

void GC_Video_ShowFatal( const char *title, const char *message )
{
	if( !gc_vi_inited )
		GC_Video_EarlyInit();
	if( !gc_xfb || !gc_rmode )
		return;

	CON_Init( gc_xfb, 8, 16, gc_rmode->fbWidth - 16, gc_rmode->xfbHeight - 32,
		gc_rmode->fbWidth * VI_DISPLAY_PIX_SZ );
	printf( "\x1b[2J\x1b[1;0H" );
	printf( "Half-Life GameCube - fatal error\n\n%s:\n%s\n\n", title, message );
	printf( "Press A / START or RESET to exit.\n" );
	fflush( stdout );

	VIDEO_SetNextFramebuffer( gc_xfb );
	VIDEO_SetBlack( FALSE );
	VIDEO_Flush();
	VIDEO_WaitVSync();

	PAD_Init();
	while( 1 )
	{
		PAD_ScanPads();
		if( PAD_ButtonsDown( 0 ) & ( PAD_BUTTON_A | PAD_BUTTON_START ))
			break;
		if( SYS_ResetButtonDown( ))
			break;
		VIDEO_WaitVSync();
	}
}
