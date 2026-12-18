/*
Copyright (C) 1997-2001 Id Software, Inc.

This program is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation; either version 2
of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.

See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, write to the Free Software
Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.

*/
// r_surf.c: surface-related refresh code

#include "r_local.h"
#include "mod_local.h"
#if XASH_GAMECUBE
#include "gc_lightmap.h"
#endif

drawsurf_t r_drawsurf;

static uint       lightleft, blocksize, sourcetstep;
static uint       lightright, lightleftstep, lightrightstep, blockdivshift;
static unsigned   blockdivmask;
static void       *prowdestbase;
static pixel_t    *pbasesource;
static int        surfrowbytes;                        // used by ASM files
static unsigned   *r_lightptr;
static int        r_stepback;
static int        r_lightwidth;
static int        r_numhblocks, r_numvblocks;
static pixel_t    *r_source, *r_sourcemax;

void R_DrawSurfaceBlock8_mip0( void );
void R_DrawSurfaceBlock8_mip1( void );
void R_DrawSurfaceBlock8_mip2( void );
void R_DrawSurfaceBlock8_mip3( void );
void R_DrawSurfaceBlock8_Generic( void );
void R_DrawSurfaceBlock8_World( void );
#if XASH_GAMECUBE
static void R_DrawSurfaceBlock_GC( void );
static void R_BuildLightTables_GC( void );
#endif

static float    worldlux_s, worldlux_t;

static void     (*surfmiptable[4])( void ) = {
	R_DrawSurfaceBlock8_mip0,
	R_DrawSurfaceBlock8_mip1,
	R_DrawSurfaceBlock8_mip2,
	R_DrawSurfaceBlock8_mip3
};

// void R_BuildLightMap (void);
static unsigned blocklights[10240]; // allow some very large lightmaps

static float           surfscale;
static qboolean        r_cache_thrash;         // set if surface cache is thrashing

static int sc_size;
#if XASH_GAMECUBE
static qboolean gc_sc_malloced = false; // R_GC_SizeSurfaceCache
static unsigned gc_sc_allocs = 0;
#endif
surfcache_t     *sc_rover;
static surfcache_t *sc_base;


static void R_BuildLightMap( void );
/*
===============
R_AddDynamicLights
===============
*/
static void R_AddDynamicLights( const msurface_t *surf )
{
	const mextrasurf_t *info = surf->info;
	int sample_frac = 1.0;

	// no dlighted surfaces here
	if( !surf->dlightbits )
		return;

	float      sample_size = gEngfuncs.Mod_SampleSizeForFace( surf );
	int        smax = ( info->lightextents[0] / sample_size ) + 1;
	int        tmax = ( info->lightextents[1] / sample_size ) + 1;
	mtexinfo_t *tex = surf->texinfo;

	if( FBitSet( tex->flags, TEX_WORLD_LUXELS ))
	{
		if( surf->texinfo->faceinfo )
			sample_frac = surf->texinfo->faceinfo->texture_step;
		else if( FBitSet( surf->texinfo->flags, TEX_EXTRA_LIGHTMAP ))
			sample_frac = LM_SAMPLE_EXTRASIZE;
		else
			sample_frac = LM_SAMPLE_SIZE;
	}

	for( int lnum = 0; lnum < MAX_DLIGHTS; lnum++ )
	{
		vec3_t impact, origin_l;
		float  dist;

		if( !FBitSet( surf->dlightbits, BIT( lnum )))
			continue; // not lit by this light

		dlight_t *dl = &gp_dlights[lnum];

		// transform light origin to local bmodel space
		if( !tr.modelviewIdentity )
			Matrix4x4_VectorITransform( RI.objectMatrix, dl->origin, origin_l );
		else
			VectorCopy( dl->origin, origin_l );

		float rad = dl->radius;
		dist = PlaneDiff( origin_l, surf->plane );
		rad -= fabs( dist );

		// rad is now the highest intensity on the plane
		float minlight = dl->minlight;
		if( rad < minlight )
			continue;

		minlight = rad - minlight;

		if( surf->plane->type < 3 )
		{
			VectorCopy( origin_l, impact );
			impact[surf->plane->type] -= dist;
		}
		else
			VectorMA( origin_l, -dist, surf->plane->normal, impact );

		float sl = DotProduct( impact, info->lmvecs[0] ) + info->lmvecs[0][3] - info->lightmapmins[0];
		float tl = DotProduct( impact, info->lmvecs[1] ) + info->lmvecs[1][3] - info->lightmapmins[1];

#if XASH_GAMECUBE
		// coloured: one accumulator per channel (R_BuildLightMap), muzzle flashes and
		// flares keep their colour like in the GL renderer
		const int clight[3] = { LightToTexGamma( dl->color.r * 4 ), LightToTexGamma( dl->color.g * 4 ), LightToTexGamma( dl->color.b * 4 ) };
		const int gcsize = smax * tmax;
#else
		int monolight = LightToTexGamma(( dl->color.r + dl->color.g + dl->color.b ) / 3 * 4 ) * 3;
#endif

		for( int t = 0; t < tmax; t++ )
		{
			int td = ( tl - sample_size * t ) * sample_frac;

			if( td < 0 )
				td = -td;

			for( int s = 0; s < smax; s++ )
			{
				int   sd = ( sl - sample_size * s ) * sample_frac;
				float dist;

				if( sd < 0 )
					sd = -sd;

				if( sd > td )
					dist = sd + ( td >> 1 );
				else
					dist = td + ( sd >> 1 );

				if( dist < minlight )
				{
#if XASH_GAMECUBE
				{
					const int idx = s + t * smax;
					const int amount = (int)(( rad - dist ) * 256 );

					if( idx < gcsize && idx < (int)( sizeof( blocklights ) / sizeof( blocklights[0] ) / 3 ))
					{
						blocklights[idx * 3 + 0] += ( amount * clight[0] ) / 256;
						blocklights[idx * 3 + 1] += ( amount * clight[1] ) / 256;
						blocklights[idx * 3 + 2] += ( amount * clight[2] ) / 256;
					}
				}
#else
					blocklights[( s + ( t * smax ))] += ((int)(( rad - dist ) * 256 ) * monolight ) / 256;
#endif
				}
			}
		}
	}
}


/*
=================
R_BuildLightmap

Combine and scale multiple lightmaps into the floating
format in r_blocklights
=================
*/
#if XASH_GAMECUBE
/*
GameCube: coloured lighting. Lightmap samples are sqrt-RGB565 (gc_lightmap.h). Each
channel is accumulated (light styles, dynamic lights), run through HL's lightgamma
over its whole range (like R_StudioLighting and the GL renderer), lifted for TVs
(GC_TVLight) and stored as a factor 0 .. GC_LIGHT_ONE in r_gclight[channel][sample]
for R_DrawSurfaceBlock_GC. blocklights[] keeps the channel average as an 8.8 light
row (0x20 .. 0x1F00) for the TEX_WORLD_LUXELS drawer.
*/
#define GC_MAX_LIGHTSAMPLES ( sizeof( blocklights ) / sizeof( blocklights[0] ) / 3 )
static uint16_t r_gclight[3][GC_MAX_LIGHTSAMPLES];
static int      r_gclightofs;
qboolean        r_gc_fullbright; // set by D_AlphaSurf for kRenderTransAdd
static int      r_gcsoffset, r_gct0, r_gcsh; // block column start, surface top row (BSP texel grid), image stretch
static int      r_gcsmax = 1, r_gctmax = 1;   // image level size
static const pixel_t *r_gcsrc;                // image level drawn from
static const pixel_t *r_gcpal;                // its palette when it is 8-bit (image_t.gcpal)
#define GC_LIGHT_SHIFT 12
#define GC_LIGHT_ONE   ( 1 << GC_LIGHT_SHIFT )
static uint16_t r_gclift[1024]; // lightgamma output -> lifted factor, R_BuildLightTables_GC

static void R_BuildLightMap( void )
{
	const msurface_t   *surf = r_drawsurf.surf;
	const mextrasurf_t *info = surf->info;
	const int          sample_size = gEngfuncs.Mod_SampleSizeForFace( surf );
	int                smax = ( info->lightextents[0] / sample_size ) + 1;
	int                tmax = ( info->lightextents[1] / sample_size ) + 1;
	int                size = smax * tmax;

	if( FBitSet( surf->flags, SURF_CONVEYOR ))
	{
		smax = ( info->lightextents[0] * 3 / sample_size ) + 1;
		size = Q_min( smax * tmax, (int)GC_MAX_LIGHTSAMPLES );
		memset( blocklights, 0xff, sizeof( uint ) * size );
		for( int i = 0; i < size; i++ )
			r_gclight[0][i] = r_gclight[1][i] = r_gclight[2][i] = GC_LIGHT_ONE;
		return;
	}

	if( size > (int)GC_MAX_LIGHTSAMPLES )
		size = GC_MAX_LIGHTSAMPLES;

	// additive brushes (title text, glows) are drawn without lightmaps, as on PC: lit by
	// the dark wall's coloured lightmap the yellow c0a0 title came out dim blue/purple
	if( r_gc_fullbright )
	{
		memset( blocklights, 0xff, sizeof( uint ) * size );
		for( int i = 0; i < size; i++ )
			r_gclight[0][i] = r_gclight[1][i] = r_gclight[2][i] = GC_LIGHT_ONE;
		return;
	}

	R_BuildLightTables_GC( ); // once
	memset( blocklights, 0, sizeof( uint ) * size * 3 );

	// add all the lightmaps: channel * 256 at normal style brightness
	for( int map = 0; map < MAXLIGHTMAPS && surf->samples; map++ )
	{
		const uint16_t *lm = (const uint16_t *)surf->samples + map * ( smax * tmax );

		if( surf->styles[map] >= 255 )
			break;

		uint scale = g_lightstylevalue[surf->styles[map]];

		for( int i = 0; i < size; i++ )
		{
			const uint v = lm[i];
			blocklights[i * 3 + 0] += GC_LM_R( v ) * scale;
			blocklights[i * 3 + 1] += GC_LM_G( v ) * scale;
			blocklights[i * 3 + 2] += GC_LM_B( v ) * scale;
		}
	}

	// add all the dynamic lights
	if( surf->dlightframe == tr.framecount )
		R_AddDynamicLights( surf );

	for( int i = 0; i < size; i++ )
	{
		uint sum = 0;

		for( int c = 0; c < 3; c++ )
		{
			const uint t = Q_min( blocklights[i * 3 + c] >> 6, 1023U ); // channel * 4
			const uint g = LightToTexGamma( t );                        // 0 .. 1023

			r_gclight[c][i] = r_gclift[g];
			sum += g;
		}
		// i <= 3 * i: never overwrites an unread channel; floor: see BLEND_LM
		blocklights[i] = Q_max( 0x20U, sum * ( 31U << 8 ) / ( 3U * 1023U ));
	}
}
#else
static void R_BuildLightMap( void )
{
	const msurface_t   *surf = r_drawsurf.surf;
	const mextrasurf_t *info = surf->info;
	const int          sample_size = gEngfuncs.Mod_SampleSizeForFace( surf );
	int                smax = ( info->lightextents[0] / sample_size ) + 1;
	int                tmax = ( info->lightextents[1] / sample_size ) + 1;
	int                size = smax * tmax;

	if( FBitSet( surf->flags, SURF_CONVEYOR ))
	{
		smax = ( info->lightextents[0] * 3 / sample_size ) + 1;
		size = smax * tmax;
		memset( blocklights, 0xff, sizeof( uint ) * size );
		return;
	}

	memset( blocklights, 0, sizeof( uint ) * size );

	// add all the lightmaps
	for( int map = 0; map < MAXLIGHTMAPS && surf->samples; map++ )
	{
#if XASH_GAMECUBE
		const uint16_t *lm = (const uint16_t *)surf->samples + map * size; // r + g + b sums, see Mod_LoadLighting
#else
		const color24 *lm = &surf->samples[map * size];
#endif

		if( surf->styles[map] >= 255 )
			break;

		uint scale = g_lightstylevalue[surf->styles[map]];

		for( int i = 0; i < size; i++ )
#if XASH_GAMECUBE
			blocklights[i] += lm[i] * scale;
#else
			blocklights[i] += ( lm[i].r + lm[i].g + lm[i].b ) * scale;
#endif
	}

	// add all the dynamic lights
	if( surf->dlightframe == tr.framecount )
		R_AddDynamicLights( surf );

	// bound, invert, and shift
	for( int i = 0; i < size; i++ )
	{
		int t;
#if XASH_GAMECUBE
		// HL lightgamma over the WHOLE range, like studio models (R_StudioLighting)
		// and the GL renderer: index = average channel * 4 (r+g+b sum * 256 / 192).
		// Upstream curved only the darkest third and stayed linear above it, so walls
		// came out flat and dark and the old post-quantization screen curve had to make
		// up for it (amplifying 565 rounding into red/green blotches).
		t = (int)Q_min( blocklights[i] / 192U, 1023U );
		// 0x20 .. 0x1F00 (row 31): room for the dither on top, and a floor because the
		// block stepping (unsigned >> of negative deltas) rounds down by up to ~30 over
		// a block: from 0 that wrapped to 0x1FFx, a full-bright speck in pitch black
		blocklights[i] = Q_max( 0x20U, LightToTexGamma( t ) * ( 31U << 8 ) / 1023U );
		continue;
#endif
		if( blocklights[i] < 65280 )
			t = LightToTexGamma( blocklights[i] >> 6 ) << 6;
		else
			t = (int)blocklights[i];

		t = bound( 0, t, 65535 * 3 );
		t = t / 2048 / 3; // (255*256 - t) >> (8 - VID_CBITS);

		// if (t < (1 << 6))
		// t = (1 << 6);
		t = t << 8;

		blocklights[i] = t;
	}
}
#endif // XASH_GAMECUBE


/*
===============
R_TextureAnimation

Returns the proper texture for a given time and surface
===============
*/
static texture_t *R_TextureAnimation( msurface_t *s )
{
	texture_t *base = s->texinfo->texture;
	int       reletive;

	if( RI.currententity && RI.currententity->curstate.frame )
	{
		if( base->alternate_anims )
			base = base->alternate_anims;
	}

	if( !base->anim_total )
		return base;

	if( base->name[0] == '-' )
	{
		int tx = (int)(( s->texturemins[0] + ( base->width << 16 )) / base->width ) % MOD_FRAMES;
		int ty = (int)(( s->texturemins[1] + ( base->height << 16 )) / base->height ) % MOD_FRAMES;

		reletive = rtable[tx][ty] % base->anim_total;
	}
	else
	{
		int speed;

		// Quake1 textures uses 10 frames per second
		if( FBitSet( R_GetTexture( base->gl_texturenum )->flags, TF_QUAKEPAL ))
			speed = 10;
		else
			speed = 20;

		reletive = (int)( gp_cl->time * speed ) % base->anim_total;
	}

	int count = 0;

	while( base->anim_min > reletive || base->anim_max <= reletive )
	{
		base = base->anim_next;

		if( !base || ++count > MOD_FRAMES )
			return s->texinfo->texture;
	}

	return base;
}

/*
===============
R_DrawSurface
===============
*/
void R_DrawSurface( void )
{
	pixel_t *basetptr;
	int     smax, tmax, twidth;
	int     u;
	int     soffset, basetoffset, texwidth;
	int     horzblockstep;
	pixel_t *pcolumndest;
	void    (*pblockdrawer)( void );
	image_t *mt;
	uint    sample_size, sample_bits, sample_pot;

	surfrowbytes = r_drawsurf.rowbytes;

	sample_size = LM_SAMPLE_SIZE_AUTO( r_drawsurf.surf );
	if( sample_size == 16 )
		sample_bits = 4, sample_pot = sample_size;
	else
	{
		sample_bits = tr.sample_bits;

		if( sample_bits == -1 )
		{
			sample_bits = 0;
			for( sample_pot = 1; sample_pot < sample_size; sample_pot <<= 1, sample_bits++ )
				;
		}
		else
			sample_pot = 1 << sample_bits;
	}
	mt = r_drawsurf.image;

	r_source = mt->pixels[r_drawsurf.surfmip];

// the fractional light values should range from 0 to (VID_GRADES - 1) << 16
// from a source range of 0 - 255

	texwidth = mt->width >> r_drawsurf.surfmip;

	blocksize = sample_pot >> r_drawsurf.surfmip;
	blockdivshift = sample_bits - r_drawsurf.surfmip;
	blockdivmask = ( 1 << blockdivshift ) - 1;

	if( sample_size == 16 )
		r_lightwidth = ( r_drawsurf.surf->info->lightextents[0] >> 4 ) + 1;
	else
		r_lightwidth = ( r_drawsurf.surf->info->lightextents[0] / sample_size ) + 1;

	r_numhblocks = r_drawsurf.surfwidth >> blockdivshift;
	r_numvblocks = r_drawsurf.surfheight >> blockdivshift;


// ==============================

#if XASH_GAMECUBE
	R_BuildLightTables_GC( ); // once
	pblockdrawer = R_DrawSurfaceBlock_GC; // every mip and sample size: coloured light
#else
	if( sample_size == 16 )
		pblockdrawer = surfmiptable[r_drawsurf.surfmip];
	else
		pblockdrawer = R_DrawSurfaceBlock8_Generic;
#endif

// TODO: only needs to be set when there is a display settings change
	horzblockstep = blocksize;

	smax = mt->width >> r_drawsurf.surfmip;
	twidth = texwidth;
	tmax = mt->height >> r_drawsurf.surfmip;
	sourcetstep = texwidth;
	r_stepback = tmax * twidth;

	r_sourcemax = r_source + ( tmax * smax );

	// glitchy and slow way to draw some lightmap
	if( r_drawsurf.surf->texinfo->flags & TEX_WORLD_LUXELS )
	{
#if XASH_GAMECUBE
		if( mt->gcpal ) // 8-bit image: the stock drawer reads 16-bit texels
			return;
#endif
		worldlux_s = r_drawsurf.surf->extents[0] / r_drawsurf.surf->info->lightextents[0];
		worldlux_t = r_drawsurf.surf->extents[1] / r_drawsurf.surf->info->lightextents[1];
		if( worldlux_s == 0 )
			worldlux_s = 1;
		if( worldlux_t == 0 )
			worldlux_t = 1;

		soffset = r_drawsurf.surf->texturemins[0];
		basetoffset = r_drawsurf.surf->texturemins[1];
		// soffset =  r_drawsurf.surf->info->lightmapmins[0] * worldlux_s;
		// basetoffset = r_drawsurf.surf->info->lightmapmins[1] * worldlux_t;
		// << 16 components are to guarantee positive values for %
		soffset = (( soffset >> r_drawsurf.surfmip ) + ( smax << 16 )) % smax;
		basetptr = &r_source[(((( basetoffset >> r_drawsurf.surfmip )
					+ ( tmax << 16 )) % tmax ) * twidth )];

		pcolumndest = r_drawsurf.surfdat;

		for( u = 0; u < r_numhblocks; u++ )
		{
			r_lightptr = blocklights + (int)( u / ( worldlux_s + 0.5f ));

			prowdestbase = pcolumndest;

			pbasesource = basetptr + soffset;

			R_DrawSurfaceBlock8_World();

			soffset = soffset + blocksize;
			if( soffset >= smax )
				soffset = 0;

			pcolumndest += horzblockstep;
		}
		return;
	}

#if XASH_GAMECUBE
	{
		// r_picmip halves world textures to fit MEM1, but surfaces address texels on the
		// BSP's full-size grid: drawing the halved image texel for texel showed every
		// texture at half scale (twice the repeats, wall seams and panel lines in the
		// wrong places). Cache mip m reads image level m - p, or stretches level 0 by
		// p - m when the cache is finer than the image.
		const int m = r_drawsurf.surfmip;
		int       p = 0, s0, t0, sp, tp;

		while( p < 3 && ( mt->width << p ) < mt->srcWidth )
			p++;
		r_gcsh = p > m ? p - m : 0;
		r_gcsrc = mt->pixels[m > p ? m - p : 0];
		r_gcpal = mt->gcpal;
		r_gcsmax = Q_max( 1, mt->width >> ( m > p ? m - p : 0 ));
		r_gctmax = Q_max( 1, mt->height >> ( m > p ? m - p : 0 ));
		sp = r_gcsmax << r_gcsh;
		tp = r_gctmax << r_gcsh;
		s0 = ( r_drawsurf.surf->info->lightmapmins[0] >> m ) % sp;
		t0 = ( r_drawsurf.surf->info->lightmapmins[1] >> m ) % tp;
		r_gct0 = t0 < 0 ? t0 + tp : t0;
		s0 = s0 < 0 ? s0 + sp : s0;

		pcolumndest = r_drawsurf.surfdat;
		for( u = 0; u < r_numhblocks; u++ )
		{
			r_gclightofs = u;
			r_gcsoffset = s0;
			prowdestbase = pcolumndest;
			R_DrawSurfaceBlock_GC();
			s0 = ( s0 + blocksize ) % sp;
			pcolumndest += horzblockstep;
		}
		return;
	}
#endif
	soffset = r_drawsurf.surf->info->lightmapmins[0];
	basetoffset = r_drawsurf.surf->info->lightmapmins[1];

// << 16 components are to guarantee positive values for %
	soffset = (( soffset >> r_drawsurf.surfmip ) + ( smax << 16 )) % smax;
	basetptr = &r_source[(((( basetoffset >> r_drawsurf.surfmip )
				+ ( tmax << 16 )) % tmax ) * twidth )];

	pcolumndest = r_drawsurf.surfdat;

	for( u = 0; u < r_numhblocks; u++ )
	{
		r_lightptr = blocklights + u;
#if XASH_GAMECUBE
		r_gclightofs = u;
#endif

		prowdestbase = pcolumndest;

		pbasesource = basetptr + soffset;

		( *pblockdrawer )();

#if XASH_GAMECUBE
		soffset = ( soffset + blocksize ) % smax; // widths need not be block multiples
#else
		soffset = soffset + blocksize;
		if( soffset >= smax )
			soffset = 0;
#endif

		pcolumndest += horzblockstep;
	}
	// test what if we have very slow cache building
	// usleep(10000);
}


// =============================================================================

#if XASH_GAMECUBE
// colormap rows scale the texel without its 3 low bits (the LSBs of r, g, b) and
// round from the middle of them (r_glblit.c); OR-ing the unscaled LSBs back put +1
// on random channels of dark colours: coloured specks in every shadow once the GC
// brightness curve lifted the darks.
//
// Only 32 light rows exist (the colormap is 512 KB already), so smooth shadow
// falloff stepped into visible bands. The light's 8 fractional bits now pick the
// row through a 4x4 ordered dither (row i, column b of the block): gradients between
// two rows become a fine, even mix of both instead of a hard edge. Light is at most
// 0x1F00 (R_BuildLightMap), so adding the dither never carries out of the row bits.
static const uint r_lmdither[4][4] =
{
	{ 0x00, 0x80, 0x20, 0xA0 },
	{ 0xC0, 0x40, 0xE0, 0x60 },
	{ 0x30, 0xB0, 0x10, 0x90 },
	{ 0xF0, 0x70, 0xD0, 0x50 },
};
#define BLEND_LM( pix, light ) vid.colormap[( pix >> 3 ) | ((( light + r_lmdither[i & 3][b & 3] ) & 0x1f00 ) << 5 )];
#else
#define BLEND_LM( pix, light ) vid.colormap[( pix >> 3 ) | (( light & 0x1f00 ) << 5 )] | ( pix & 7 );
#endif

#if XASH_GAMECUBE
/*
Coloured surface lighting, quantized ONCE per pixel like a real renderer:
  value = texel (5 bits per channel, green on the red/blue grid) * light (12-bit factor)
  out   = ( value + dither ) >> 12, one 4x4 ordered dither value for all three channels.
Rounding each channel on its own (or dithering the light per channel) let a black
texel under coloured light come out (1,0,1), (0,1,0)...: rainbow specks on every dark
detail. With one shared threshold the channels round together, so near-black stays
black / dark grey, and the light is continuous instead of 32 rows.
*/
static pixel_t  r_gcenc_r[32], r_gcenc_g[32], r_gcenc_b[32]; // 5-bit value -> pixel_t bits
static byte     r_gcg6to5[64];
static qboolean r_gctab_built;

static const int r_gcdither[4][4] =
{
#define D( x ) (( x ) * ( GC_LIGHT_ONE / 16 ) + ( GC_LIGHT_ONE / 32 ))
	{ D( 0 ), D( 8 ), D( 2 ), D( 10 ) },
	{ D( 12 ), D( 4 ), D( 14 ), D( 6 ) },
	{ D( 3 ), D( 11 ), D( 1 ), D( 9 ) },
	{ D( 15 ), D( 7 ), D( 13 ), D( 5 ) },
#undef D
};

static void R_BuildLightTables_GC( void )
{
	if( r_gctab_built )
		return;
	for( uint v = 0; v < 32; v++ )
	{
		const uint g = GC_G5TO6( v );
		r_gcenc_r[v] = (pixel_t)(((( v >> 2 ) & MASK( 3 )) << 13 ) | MOVE_BIT( v, 1, 5 ) | MOVE_BIT( v, 0, 2 ));
		r_gcenc_g[v] = (pixel_t)(((( g >> 3 ) & MASK( 3 )) << 10 ) | MOVE_BIT( g, 2, 7 ) | MOVE_BIT( g, 1, 4 ) | MOVE_BIT( g, 0, 1 ));
		r_gcenc_b[v] = (pixel_t)(((( v >> 3 ) & MASK( 2 )) << 8 ) | MOVE_BIT( v, 2, 6 ) | MOVE_BIT( v, 1, 3 ) | MOVE_BIT( v, 0, 0 ));
	}
	for( uint c = 0; c < 64; c++ )
		r_gcg6to5[c] = (byte)GC_G6TO5( c );
	// lightgamma output (0..1023) -> TV-lifted factor. The block interpolation rounds
	// each step down (< 1 per step, < 30 over a block), so a floor of 32 (0.8 %)
	// keeps every light >= 2 and every table index >= 0
	for( int i = 0; i < 1024; i++ )
		r_gclift[i] = (uint16_t)Q_max( 32, (int)( GC_TVLight( i / 1023.0f ) * GC_LIGHT_ONE + 0.5f ));
	r_gctab_built = true;
}

static void R_DrawSurfaceBlock_GC( void )
{
	const int     bs = (int)blocksize, sh = (int)blockdivshift;
	const pixel_t *screen = vid.screen;
	pixel_t       *prowdest = prowdestbase;
	const int     tsh = r_gcsh, sp = r_gcsmax << tsh, tp = r_gctmax << tsh;
	const pixel_t *prow;
	const byte    *prow8;
	const pixel_t *pal = r_gcpal;
	int           lp = r_gclightofs, t = r_gct0;
	int           col[16];

	// Texel addressing in the BSP's texel grid (see R_DrawSurface): a halved (r_picmip)
	// image is stretched back by tsh, and every column and row wraps on its own (blocks
	// need not fit the texture: the stock drawers read past the mip there)
	for( int b = 0; b < bs; b++ )
		col[b] = (( r_gcsoffset + b ) % sp ) >> tsh;
	prow = r_gcsrc + ( t >> tsh ) * r_gcsmax;
	prow8 = (const byte *)r_gcsrc + ( t >> tsh ) * r_gcsmax;

	for( int v = 0; v < r_numvblocks; v++ )
	{
		int left[3], right[3], leftstep[3], rightstep[3];

		for( int c = 0; c < 3; c++ )
		{
			left[c] = r_gclight[c][lp];
			right[c] = r_gclight[c][lp + 1];
			leftstep[c] = ( r_gclight[c][lp + r_lightwidth] - left[c] ) >> sh;
			rightstep[c] = ( r_gclight[c][lp + r_lightwidth + 1] - right[c] ) >> sh;
		}
		lp += r_lightwidth;

		for( int i = 0; i < bs; i++ )
		{
			const int *dith = r_gcdither[i & 3];
			int lr = right[0], lg = right[1], lb = right[2];
			const int sr = ( left[0] - right[0] ) >> sh;
			const int sg = ( left[1] - right[1] ) >> sh;
			const int sb = ( left[2] - right[2] ) >> sh;

			for( int b = bs - 1; b >= 0; b-- )
			{
				const pixel_t pix = pal ? pal[prow8[col[b]]] : prow[col[b]];

				if( pix == TRANSPARENT_COLOR )
					prowdest[b] = TRANSPARENT_COLOR;
				else
				{
					const uint c565 = screen[pix];
					const int  d = dith[b & 3];

					prowdest[b] = r_gcenc_r[((int)( c565 >> 11 ) * lr + d ) >> GC_LIGHT_SHIFT]
						| r_gcenc_g[((int)r_gcg6to5[( c565 >> 5 ) & 63] * lg + d ) >> GC_LIGHT_SHIFT]
						| r_gcenc_b[((int)( c565 & 31 ) * lb + d ) >> GC_LIGHT_SHIFT];
				}
				lr += sr;
				lg += sg;
				lb += sb;
			}

			if( ++t >= tp )
				t = 0;
			prow = r_gcsrc + ( t >> tsh ) * r_gcsmax;
			prow8 = (const byte *)r_gcsrc + ( t >> tsh ) * r_gcsmax;
			for( int c = 0; c < 3; c++ )
			{
				left[c] += leftstep[c];
				right[c] += rightstep[c];
			}
			prowdest += surfrowbytes;
		}
	}
}
#endif

/*
================
R_DrawSurfaceBlock8_World

Does not draw lightmap correclty, but scale it correctly. Better than nothing
================
*/
void R_DrawSurfaceBlock8_World( void )
{
	int     v, i, b;
	uint    lightstep, lighttemp, light;
	pixel_t pix, *psource, *prowdest;
	int     lightpos = 0;

	psource = pbasesource;
	prowdest = prowdestbase;

	for( v = 0; v < r_numvblocks; v++ )
	{
		// FIXME: make these locals?
		// FIXME: use delta rather than both right and left, like ASM?
		lightleft = r_lightptr[( lightpos / r_lightwidth ) * r_lightwidth];
		lightright = r_lightptr[( lightpos / r_lightwidth ) * r_lightwidth + 1];
		lightpos += r_lightwidth / worldlux_s;
		lightleftstep = ( r_lightptr[( lightpos / r_lightwidth ) * r_lightwidth] - lightleft ) >> ( 4 - r_drawsurf.surfmip );
		lightrightstep = ( r_lightptr[( lightpos / r_lightwidth ) * r_lightwidth + 1] - lightright ) >> ( 4 - r_drawsurf.surfmip );

		for( i = 0; i < blocksize; i++ )
		{
			lighttemp = lightleft - lightright;
			lightstep = lighttemp >> ( 4 - r_drawsurf.surfmip );

			light = lightright;

			for( b = blocksize - 1; b >= 0; b-- )
			{
				// pix = psource[(uint)(b * worldlux_s)];
				pix = psource[b];
				prowdest[b] = BLEND_LM( pix, light );
				if( pix == TRANSPARENT_COLOR )
					prowdest[b] = TRANSPARENT_COLOR;
				// ((unsigned char *)vid.colormap)
				// [(light & 0xFF00) + pix];
				light += lightstep;
			}

			psource += sourcetstep;
			lightright += lightrightstep;
			lightleft += lightleftstep;
			prowdest += surfrowbytes;
		}

		if( psource >= r_sourcemax )
			psource -= r_stepback;
	}
}


/*
================
R_DrawSurfaceBlock8_Generic
================
*/
void R_DrawSurfaceBlock8_Generic( void )
{
	int     v, i, b;
	uint    lightstep, lighttemp, light;
	pixel_t pix, *psource, *prowdest;

	psource = pbasesource;
	prowdest = prowdestbase;

	for( v = 0; v < r_numvblocks; v++ )
	{
		// FIXME: make these locals?
		// FIXME: use delta rather than both right and left, like ASM?
		lightleft = r_lightptr[0];
		lightright = r_lightptr[1];
		r_lightptr += r_lightwidth;
		lightleftstep = ( r_lightptr[0] - lightleft ) >> ( 4 - r_drawsurf.surfmip );
		lightrightstep = ( r_lightptr[1] - lightright ) >> ( 4 - r_drawsurf.surfmip );

		for( i = 0; i < blocksize; i++ )
		{
			lighttemp = lightleft - lightright;
			lightstep = lighttemp >> ( 4 - r_drawsurf.surfmip );

			light = lightright;

			for( b = blocksize - 1; b >= 0; b-- )
			{
				pix = psource[b];
				prowdest[b] = BLEND_LM( pix, light );
				if( pix == TRANSPARENT_COLOR )
					prowdest[b] = TRANSPARENT_COLOR;
				// ((unsigned char *)vid.colormap)
				// [(light & 0xFF00) + pix];
				light += lightstep;
			}

			psource += sourcetstep;
			lightright += lightrightstep;
			lightleft += lightleftstep;
			prowdest += surfrowbytes;
		}

		if( psource >= r_sourcemax )
			psource -= r_stepback;
	}
}


/*
================
R_DrawSurfaceBlock8_mip0
================
*/
void R_DrawSurfaceBlock8_mip0( void )
{
	int     v, i, b;
	uint    lightstep, lighttemp, light;
	pixel_t pix, *psource, *prowdest;

	psource = pbasesource;
	prowdest = prowdestbase;

	for( v = 0; v < r_numvblocks; v++ )
	{
		// FIXME: make these locals?
		// FIXME: use delta rather than both right and left, like ASM?
		lightleft = r_lightptr[0];
		lightright = r_lightptr[1];
		r_lightptr += r_lightwidth;
		lightleftstep = ( r_lightptr[0] - lightleft ) >> 4;
		lightrightstep = ( r_lightptr[1] - lightright ) >> 4;

		for( i = 0; i < 16; i++ )
		{
			lighttemp = lightleft - lightright;
			lightstep = lighttemp >> 4;

			light = lightright;

			for( b = 15; b >= 0; b-- )
			{
				pix = psource[b];
				prowdest[b] = BLEND_LM( pix, light );
				if( pix == TRANSPARENT_COLOR )
					prowdest[b] = TRANSPARENT_COLOR;

				// pix;
				// ((unsigned char *)vid.colormap)
				// [(light & 0xFF00) + pix];
				light += lightstep;
			}

			psource += sourcetstep;
			lightright += lightrightstep;
			lightleft += lightleftstep;
			prowdest += surfrowbytes;
		}

		if( psource >= r_sourcemax )
			psource -= r_stepback;
	}
}


/*
================
R_DrawSurfaceBlock8_mip1
================
*/
void R_DrawSurfaceBlock8_mip1( void )
{
	int     v, i, b;
	uint    lightstep, lighttemp, light;
	pixel_t pix, *psource, *prowdest;

	psource = pbasesource;
	prowdest = prowdestbase;

	for( v = 0; v < r_numvblocks; v++ )
	{
		// FIXME: make these locals?
		// FIXME: use delta rather than both right and left, like ASM?
		lightleft = r_lightptr[0];
		lightright = r_lightptr[1];
		r_lightptr += r_lightwidth;
		lightleftstep = ( r_lightptr[0] - lightleft ) >> 3;
		lightrightstep = ( r_lightptr[1] - lightright ) >> 3;

		for( i = 0; i < 8; i++ )
		{
			lighttemp = lightleft - lightright;
			lightstep = lighttemp >> 3;

			light = lightright;

			for( b = 7; b >= 0; b-- )
			{
				pix = psource[b];
				prowdest[b] = BLEND_LM( pix, light );
				// ((unsigned char *)vid.colormap)
				// [(light & 0xFF00) + pix];
				light += lightstep;
			}

			psource += sourcetstep;
			lightright += lightrightstep;
			lightleft += lightleftstep;
			prowdest += surfrowbytes;
		}

		if( psource >= r_sourcemax )
			psource -= r_stepback;
	}
}


/*
================
R_DrawSurfaceBlock8_mip2
================
*/
void R_DrawSurfaceBlock8_mip2( void )
{
	int     v, i, b;
	uint    lightstep, lighttemp, light;
	pixel_t pix, *psource, *prowdest;

	psource = pbasesource;
	prowdest = prowdestbase;

	for( v = 0; v < r_numvblocks; v++ )
	{
		// FIXME: make these locals?
		// FIXME: use delta rather than both right and left, like ASM?
		lightleft = r_lightptr[0];
		lightright = r_lightptr[1];
		r_lightptr += r_lightwidth;
		lightleftstep = ( r_lightptr[0] - lightleft ) >> 2;
		lightrightstep = ( r_lightptr[1] - lightright ) >> 2;

		for( i = 0; i < 4; i++ )
		{
			lighttemp = lightleft - lightright;
			lightstep = lighttemp >> 2;

			light = lightright;

			for( b = 3; b >= 0; b-- )
			{
				pix = psource[b];
				prowdest[b] = BLEND_LM( pix, light );;
				// ((unsigned char *)vid.colormap)
				// [(light & 0xFF00) + pix];
				light += lightstep;
			}

			psource += sourcetstep;
			lightright += lightrightstep;
			lightleft += lightleftstep;
			prowdest += surfrowbytes;
		}

		if( psource >= r_sourcemax )
			psource -= r_stepback;
	}
}


/*
================
R_DrawSurfaceBlock8_mip3
================
*/
void R_DrawSurfaceBlock8_mip3( void )
{
	int     v, i, b;
	uint    lightstep, lighttemp, light;
	pixel_t pix, *psource, *prowdest;

	psource = pbasesource;
	prowdest = prowdestbase;

	for( v = 0; v < r_numvblocks; v++ )
	{
		// FIXME: make these locals?
		// FIXME: use delta rather than both right and left, like ASM?
		lightleft = r_lightptr[0];
		lightright = r_lightptr[1];
		r_lightptr += r_lightwidth;
		lightleftstep = ( r_lightptr[0] - lightleft ) >> 1;
		lightrightstep = ( r_lightptr[1] - lightright ) >> 1;

		for( i = 0; i < 2; i++ )
		{
			lighttemp = lightleft - lightright;
			lightstep = lighttemp >> 1;

			light = lightright;

			for( b = 1; b >= 0; b-- )
			{
				pix = psource[b];
				prowdest[b] = BLEND_LM( pix, light );;
				// ((unsigned char *)vid.colormap)
				// [(light & 0xFF00) + pix];
				light += lightstep;
			}

			psource += sourcetstep;
			lightright += lightrightstep;
			lightleft += lightleftstep;
			prowdest += surfrowbytes;
		}

		if( psource >= r_sourcemax )
			psource -= r_stepback;
	}
}

// ============================================================================
/*
================
R_InitCaches

================
*/
void R_InitCaches( void )
{
	int size;
	int pix;

	// calculate size to allocate
	if( sw_surfcacheoverride.value )
	{
		size = sw_surfcacheoverride.value;
	}
	else
	{
#if XASH_GAMECUBE
		// 24 MB MEM1: a smaller cache only costs extra surface rebuilds, never correctness
		size = 640 * 1024; // 24 MB MEM1 (400x300 x 16-bit: ~2.7 screens of surfaces)
		(void)pix;
#else
		size = SURFCACHE_SIZE_AT_320X240 * 2;

		pix = vid.width * vid.height * 2;
		if( pix > 64000 )
			size += ( pix - 64000 ) * 3;
#endif
	}

	// round up to page size
	size = ( size + 8191 ) & ~8191;

	gEngfuncs.Con_Printf( "%s surface cache\n", Q_memprint( size ));

	sc_size = size;
	if( sc_base )
	{
		D_FlushCaches(  );
#if XASH_GAMECUBE
		if( gc_sc_malloced )
			free( sc_base );
		else
#endif
		Mem_Free( sc_base );
#if XASH_GAMECUBE
		gc_sc_malloced = false;
#endif
	}
	sc_base = (surfcache_t *)Mem_Calloc( r_temppool, size );
	sc_rover = sc_base;

	sc_base->next = NULL;
	sc_base->owner = NULL;
	sc_base->size = sc_size;
}


#if XASH_GAMECUBE
#include <ogc/system.h>
#include <malloc.h>
/*
==================
R_GC_SizeSurfaceCache

The surface cache is first allocated at boot, before the map is loaded, so it has to
be small (640 KB). Once the map is in memory the free MEM1 is known: grow it into the
untouched arena, keeping GC_SURF_RESERVE for everything allocated later. A cache too
small for the view rebuilds (relights and redraws) every visible surface every frame,
which was ~70% of the frame time. Done once per boot, before any surface is cached
(every level change reboots), so no cache pointer can be left dangling.
==================
*/
#define GC_SURF_MAX     ( 2048 * 1024 )
#define GC_SURF_RESERVE ( 1024 * 1024 ) // c2a5 has always played with ~1 MB free in all

void R_GC_SizeSurfaceCache( void )
{
	static qboolean done = false;
	size_t arena = SYS_GetArena1Size(), want;
	surfcache_t *nb;

	if( done || gc_sc_allocs || sw_surfcacheoverride.value || !sc_base )
		return;
	done = true;
	want = arena > GC_SURF_RESERVE ? arena - GC_SURF_RESERVE : 0;
	if( want > GC_SURF_MAX )
		want = GC_SURF_MAX;
	want &= ~8191U;
	if( want < (size_t)sc_size + 128 * 1024 )
	{
		gEngfuncs.Con_Printf( "surface cache stays %s (MEM1 arena %u KB)\n", Q_memprint( sc_size ), (unsigned)( arena >> 10 ));
		return;
	}
	nb = (surfcache_t *)memalign( 32, want );
	if( !nb )
		return;
	memset( nb, 0, want );
	if( gc_sc_malloced )
		free( sc_base );
	else
		Mem_Free( sc_base );
	gc_sc_malloced = true;
	sc_base = nb;
	sc_size = (int)want;
	sc_rover = sc_base;
	sc_base->next = NULL;
	sc_base->owner = NULL;
	sc_base->size = sc_size;
	gEngfuncs.Con_Printf( "%s surface cache for this map (MEM1 arena %u KB before)\n", Q_memprint( sc_size ), (unsigned)( arena >> 10 ));
}
#endif

/*
==================
D_FlushCaches
==================
*/
void D_FlushCaches( void )
{
	// if newmap, surfaces already freed
	if( !tr.map_unload )
	{
		for( surfcache_t *c = sc_base; c; c = c->next )
		{
			if( c->owner )
				*c->owner = NULL;
		}
	}

	sc_rover = sc_base;
	sc_base->next = NULL;
	sc_base->owner = NULL;
	sc_base->size = sc_size;
}

/*
=================
D_SCAlloc
=================
*/
static surfcache_t     *D_SCAlloc( int width, int size )
{
	surfcache_t *new;
	qboolean    wrapped_this_time;

	if(( width < 0 ))// || (width > 256))
		gEngfuncs.Host_Error( "%s: bad cache width %d\n", __func__, width );

	if(( size <= 0 ) || ( size > 0x10000000 ))
		gEngfuncs.Host_Error( "%s: bad cache size %d\n", __func__, size );

	size = offsetof( surfcache_t, data ) + size;
#if XASH_GAMECUBE
	gc_sc_allocs++;
#endif
	size = ( size + 3 ) & ~3;
	if( size > sc_size )
		gEngfuncs.Host_Error( "%s: %i > cache size of %i", __func__, size, sc_size );

// if there is not size bytes after the rover, reset to the start
	wrapped_this_time = false;

	if( !sc_rover || (byte *)sc_rover - (byte *)sc_base > sc_size - size )
	{
		if( sc_rover )
		{
			wrapped_this_time = true;
		}
		sc_rover = sc_base;
	}

// colect and free surfcache_t blocks until the rover block is large enough
	new = sc_rover;
	if( sc_rover->owner )
		*sc_rover->owner = NULL;

	while( new->size < size )
	{
		// free another
		sc_rover = sc_rover->next;
		if( !sc_rover )
			gEngfuncs.Host_Error( "%s: hit the end of memory", __func__ );
		if( sc_rover->owner )
			*sc_rover->owner = NULL;

		new->size += sc_rover->size;
		new->next = sc_rover->next;
	}

// create a fragment out of any leftovers
	if( new->size - size > 256 )
	{
		sc_rover = (surfcache_t *)((byte *)new + size );
		sc_rover->size = new->size - size;
		sc_rover->next = new->next;
		sc_rover->width = 0;
		sc_rover->owner = NULL;
		new->next = sc_rover;
		new->size = size;
	}
	else
		sc_rover = new->next;

	new->width = width;
// DEBUG
	if( width > 0 )
		new->height = ( size - sizeof( *new ) + sizeof( new->data )) / width;

	new->owner = NULL; // should be set properly after return

	if( d_roverwrapped )
	{
		if( wrapped_this_time || ( sc_rover >= d_initial_rover ))
			r_cache_thrash = true;
	}
	else if( wrapped_this_time )
	{
		d_roverwrapped = true;
	}

	return new;
}

// =============================================================================
static void R_DrawSurfaceDecals( void )
{
	msurface_t *fa = r_drawsurf.surf;

	for( decal_t *p = fa->pdecals; p; p = p->pnext )
	{
		pixel_t      *dest, *source;
		image_t      *tex = R_GetTexture( p->texture );
		int          s1 = 0, t1 = 0, s2 = tex->width, t2 = tex->height;
		unsigned int height;
		unsigned int f, fstep;
		int          skip;
		pixel_t      *buffer;
		qboolean     transparent;
		int          x, y, u, v, sv, w, h;
		vec3_t       basis[3];

		vec4_t textureU = Vec4( fa->texinfo->vecs[0] );
		vec4_t textureV = Vec4( fa->texinfo->vecs[1] );

		R_DecalComputeBasis( fa, 0, basis );

		w = fabs( tex->width * DotProduct( textureU, basis[0] ))
		    + fabs( tex->height * DotProduct( textureU, basis[1] ));
		h = fabs( tex->width * DotProduct( textureV, basis[0] ))
		    + fabs( tex->height * DotProduct( textureV, basis[1] ));

		// project decal center into the texture space of the surface
		x = DotProduct( p->position, textureU ) + textureU[3] - fa->texturemins[0] - w / 2;
		y = DotProduct( p->position, textureV ) + textureV[3] - fa->texturemins[1] - h / 2;

		x = x >> r_drawsurf.surfmip;
		y = y >> r_drawsurf.surfmip;
		w = w >> r_drawsurf.surfmip;
		h = h >> r_drawsurf.surfmip;

		if( w < 1 || h < 1 )
			continue;

		if( x < 0 )
		{
			s1 += ( -x ) * ( s2 - s1 ) / w;
			x = 0;
		}
		if( x + w > r_drawsurf.surfwidth )
		{
			s2 -= ( x + w - r_drawsurf.surfwidth ) * ( s2 - s1 ) / w;
			w = r_drawsurf.surfwidth - x;
		}
		if( y + h > r_drawsurf.surfheight )
		{
			t2 -= ( y + h - r_drawsurf.surfheight ) * ( t2 - t1 ) / h;
			h = r_drawsurf.surfheight - y;
		}

		if( s1 < 0 )
			s1 = 0;
		if( t1 < 0 )
			t1 = 0;

		if( s2 > tex->width )
			s2 = tex->width;
		if( t2 > tex->height )
			t2 = tex->height;

		if( !tex->pixels[0] || s1 >= s2 || t1 >= t2 || !w )
			continue;

		if( tex->alpha_pixels )
		{
			buffer = tex->alpha_pixels;
			transparent = true;
		}
		else
			buffer = tex->pixels[0];

		height = h;
		if( y < 0 )
		{
			skip = -y;
			height += y;
			y = 0;
		}
		else
			skip = 0;

		dest = ((pixel_t *)r_drawsurf.surfdat ) + y * r_drawsurf.rowbytes + x;

		for( v = 0; v < height; v++ )
		{
			// int alpha1 = vid.alpha;
			sv = ( skip + v ) * ( t2 - t1 ) / h + t1;
			source = buffer + sv * tex->width + s1;

			{
				f = 0;
				fstep = ( s2 - s1 ) * 0x10000 / w;
				if( w == s2 - s1 )
					fstep = 0x10000;

				for( u = 0; u < w; u++ )
				{
					pixel_t src = source[f >> 16];
					int     alpha = 7;
					f += fstep;

					if( transparent )
					{
						alpha &= src >> ( 16 - 3 );
						src = src << 3;
					}

					if( alpha <= 0 )
						continue;

					if( alpha < 7 )        // && (vid.rendermode == kRenderTransAlpha || vid.rendermode == kRenderTransTexture ) )
					{
						pixel_t screen = dest[u];         //  | 0xff & screen & src ;
						if( screen == TRANSPARENT_COLOR )
							continue;
						dest[u] = BLEND_ALPHA( alpha, src, screen );

					}
					else
						dest[u] = src;

				}
			}
			dest += r_drawsurf.rowbytes;
		}
	}

}

/*
================
D_CacheSurface
================
*/
surfcache_t *D_CacheSurface( msurface_t *surface, int miplevel )
{
	surfcache_t *cache;
//
// if the surface is animating or flashing, flush the cache
//
	r_drawsurf.image = R_GetTexture( R_TextureAnimation( surface )->gl_texturenum );

	// does not support conveyors with world luxels now
	if( surface->texinfo->flags & TEX_WORLD_LUXELS )
		surface->flags &= ~SURF_CONVEYOR;

	if( surface->flags & SURF_CONVEYOR )
	{
		if( miplevel >= 1 )
		{
			surface->extents[0] = surface->info->lightextents[0] * LM_SAMPLE_SIZE_AUTO( r_drawsurf.surf ) * 2;
			surface->info->lightmapmins[0] = -surface->info->lightextents[0] * LM_SAMPLE_SIZE_AUTO( r_drawsurf.surf );
		}
		else
		{
			surface->extents[0] = surface->info->lightextents[0] * LM_SAMPLE_SIZE_AUTO( r_drawsurf.surf );
			surface->info->lightmapmins[0] = -surface->info->lightextents[0] * LM_SAMPLE_SIZE_AUTO( r_drawsurf.surf ) / 2;
		}
	}
	/// todo: port this
	// r_drawsurf.lightadj[0] = r_newrefdef.lightstyles[surface->styles[0]].white*128;
	// r_drawsurf.lightadj[1] = r_newrefdef.lightstyles[surface->styles[1]].white*128;
	// r_drawsurf.lightadj[2] = r_newrefdef.lightstyles[surface->styles[2]].white*128;
	// r_drawsurf.lightadj[3] = r_newrefdef.lightstyles[surface->styles[3]].white*128;

//
// see if the cache holds apropriate data
//
	cache = CACHESPOT( surface )[miplevel];

	// check for lightmap modification
	for( int maps = 0; maps < MAXLIGHTMAPS && surface->styles[maps] != 255; maps++ )
	{
		if( g_lightstylevalue[surface->styles[maps]] != surface->cached_light[maps] )
		{
			surface->dlightframe = tr.framecount;
		}
	}


	if( cache && !cache->dlight && surface->dlightframe != tr.framecount
	    && cache->image == r_drawsurf.image
	    && cache->lightadj[0] == r_drawsurf.lightadj[0]
	    && cache->lightadj[1] == r_drawsurf.lightadj[1]
	    && cache->lightadj[2] == r_drawsurf.lightadj[2]
	    && cache->lightadj[3] == r_drawsurf.lightadj[3] )
		return cache;

	if( surface->dlightframe == tr.framecount )
	{
		// invalidate dlight cache
		for( int i = 0; i < 4; i++ )
		{
			if( CACHESPOT( surface )[i] )
				CACHESPOT( surface )[i]->image = NULL;
		}
	}
//
// determine shape of surface
//
	surfscale = 1.0 / ( 1 << miplevel );
	r_drawsurf.surfmip = miplevel;
	if( surface->flags & SURF_CONVEYOR )
		r_drawsurf.surfwidth = surface->extents[0] >> miplevel;
	else
		r_drawsurf.surfwidth = surface->info->lightextents[0] >> miplevel;
	r_drawsurf.rowbytes = r_drawsurf.surfwidth;
	r_drawsurf.surfheight = surface->info->lightextents[1] >> miplevel;

	// use texture space if world luxels used
	if( surface->texinfo->flags & TEX_WORLD_LUXELS )
	{
		r_drawsurf.surfwidth = surface->extents[0] >> miplevel;
		r_drawsurf.rowbytes = r_drawsurf.surfwidth;
		r_drawsurf.surfheight = surface->extents[1] >> miplevel;
	}


//
// allocate memory if needed
//
	if( !cache ) // if a texture just animated, don't reallocate it
	{
		cache = D_SCAlloc( r_drawsurf.surfwidth,
				   r_drawsurf.surfwidth * r_drawsurf.surfheight * 2 );
		CACHESPOT( surface )[miplevel] = cache;
		cache->owner = &CACHESPOT( surface )[miplevel];
		cache->mipscale = surfscale;
	}

	if( surface->dlightframe == tr.framecount )
		cache->dlight = 1;
	else
		cache->dlight = 0;

	r_drawsurf.surfdat = (pixel_t *)cache->data;

	cache->image = r_drawsurf.image;
	cache->lightadj[0] = r_drawsurf.lightadj[0];
	cache->lightadj[1] = r_drawsurf.lightadj[1];
	cache->lightadj[2] = r_drawsurf.lightadj[2];
	cache->lightadj[3] = r_drawsurf.lightadj[3];
	R_UpdateSurfaceCachedLight( surface );
//
// draw and light the surface texture
//
	r_drawsurf.surf = surface;

	// c_surf++;

	// calculate the lightings
	R_BuildLightMap( );

	// rasterize the surface into the cache
	R_DrawSurface();
	R_DrawSurfaceDecals();

	return cache;
}


