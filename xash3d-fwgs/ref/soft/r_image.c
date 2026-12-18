/*
gl_image.c - texture uploading and processing
Copyright (C) 2010 Uncle Mike

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.
*/

#include "r_local.h"
#if XASH_GAMECUBE
#include <ogc/system.h>
#define GC_MDL_FULLRES_FREE  ( 3072 * 1024 )
#define GC_MDL_FULLRES_EXTRA ( 320 * 1024 ) // c2a5 (tightest) keeps the free MEM1 it had with halved 16-bit skins
static void GL_GCSkinView( image_t *image );

// 8-bit palettes are shared: every new image first tries to fit its colours into the
// palette the previous image of the same kind (with / without alpha) left open,
// appending (earlier indices never move). Sprite frames, skins of one model and runs of
// world textures end up in one block instead of a 512-1024 byte palette per image.
typedef struct gcpalblk_s
{
	int     refs;
	int     pad;
	pixel_t pal[512]; // 256 colours, then 256 alpha_pixels-style entries (alpha blocks only)
} gcpalblk_t;

static struct
{
	gcpalblk_t *blk; // holds one reference
	uint       keys[512];
	byte       slot[512];
	byte       rgb[256][3];
	uint       n;
} gc_openpal[2];

static gcpalblk_t *GL_GCPalAlloc( qboolean alpha )
{
	gcpalblk_t *b = (gcpalblk_t *)Mem_Calloc( r_temppool, offsetof( gcpalblk_t, pal ) + ( alpha ? 512 : 256 ) * sizeof( pixel_t ));

	b->refs = 1;
	return b;
}

static void GL_GCPalRelease( pixel_t *pal )
{
	gcpalblk_t *b;

	if( !pal )
		return;
	b = (gcpalblk_t *)((byte *)pal - offsetof( gcpalblk_t, pal ));
	if( --b->refs <= 0 )
		Mem_Free( b );
}
#endif

#define TEXTURES_HASH_SIZE ( MAX_TEXTURES >> 2 )

static image_t r_images[MAX_TEXTURES];
static image_t *r_imagesHashTable[TEXTURES_HASH_SIZE];
static uint    r_numImages;
extern convar_t r_picmip;

#define IsLightMap( tex ) ( FBitSet(( tex )->flags, TF_ATLAS_PAGE ))
/*
=================
R_GetTexture

acess to array elem
=================
*/
image_t *R_GetTexture( unsigned int texnum )
{
	if( texnum >= MAX_TEXTURES )
	{
		gEngfuncs.Host_Error( "%s: texnum (%u) >= MAX_TEXTURES (%d)\n", __func__, texnum, MAX_TEXTURES );
		texnum = 0;
	}

	return &r_images[texnum];
}

/*
=================
GL_Bind
=================
*/
void GAME_EXPORT GL_Bind( int tmu, unsigned int texnum )
{
	image_t *image = &r_images[texnum];
#if XASH_GAMECUBE
	GL_GCSkinView( image );
	r_affinetridesc.pskin = image->gc8;
	r_skinpal = image->gcpal;

	if( vid.rendermode == kRenderNormal )
		d_pdrawspans = R_PolysetFillSpans8;
	else if( vid.rendermode == kRenderTransAdd && image->gcapal )
		r_skinpal = image->gcapal, d_pdrawspans = R_PolysetDrawSpansTextureAdditive;
	else if( vid.rendermode == kRenderTransAdd )
		d_pdrawspans = R_PolysetDrawSpansAdditive;
	else if( vid.rendermode == kRenderGlow )
		d_pdrawspans = R_PolysetDrawSpansGlow;
	else if( image->gcapal )
		r_skinpal = image->gcapal, d_pdrawspans = R_PolysetDrawSpansTextureBlended;
	else
		d_pdrawspans = R_PolysetDrawSpansBlended;
	r_affinetridesc.skinwidth = image->width;
	r_affinetridesc.skinheight = image->height;
	return;
#endif

	if( vid.rendermode == kRenderNormal )
	{
		r_affinetridesc.pskin = image->pixels[0];
		d_pdrawspans = R_PolysetFillSpans8;
	}
	else if( vid.rendermode == kRenderTransAdd && image->alpha_pixels )
	{
		r_affinetridesc.pskin = image->alpha_pixels;
		d_pdrawspans = R_PolysetDrawSpansTextureAdditive;
	}
	else if( vid.rendermode == kRenderTransAdd )
	{
		r_affinetridesc.pskin = image->pixels[0];
		d_pdrawspans = R_PolysetDrawSpansAdditive;
	}
	else if( vid.rendermode == kRenderGlow )
	{
		r_affinetridesc.pskin = image->pixels[0];
		d_pdrawspans = R_PolysetDrawSpansGlow;
	}
	else if( image->alpha_pixels )
	{
		r_affinetridesc.pskin = image->alpha_pixels;
		d_pdrawspans = R_PolysetDrawSpansTextureBlended;
	}
	else
	{
		r_affinetridesc.pskin = image->pixels[0];
		d_pdrawspans = R_PolysetDrawSpansBlended;
	}

	r_affinetridesc.skinwidth = image->width;
	r_affinetridesc.skinheight = image->height;
}

/*
==================
GL_CalcTextureSize
==================
*/
static size_t GL_CalcTextureSize( int width, int height, int depth )
{
	return width * height * 2;
}

/*
================
GL_SetTextureDimensions
================
*/
static void GL_SetTextureDimensions( image_t *tex, int width, int height, int depth )
{
	int maxTextureSize = 1024;
	int maxDepthSize = 1;

	// store original sizes
	tex->srcWidth = width;
	tex->srcHeight = height;

	int picmip = (int)r_picmip.value;
#if XASH_GAMECUBE
	// the skybox sampler (r_edge.c) is resolution independent: picmip the six
	// 256x256 faces too (saves ~576 KB of MEM1)
	// water ("!name" / "*name") is drawn by the turbulent spans, which assume 64x64: keep it
	if( Q_strstr( tex->name, ":!" ) || Q_strstr( tex->name, ":*" ))
		picmip = 0;
	// studio skins (8-bit, GL_UploadGC8): full resolution for the first
	// GC_MDL_FULLRES_EXTRA bytes over the halved size (every map boots fresh, so this is
	// per map), weapons in hand and characters first: pickups / third-person weapons
	// (w_, p_) are small on screen and stay halved. Precache order puts the view
	// models (W_Precache, worldspawn) ahead of the map's monsters.
	if( Q_stristr( tex->name, ".mdl" ))
	{
		static size_t gc_mdl_extra;
		const char *m = Q_stristr( tex->name, "models/" );
		const size_t extra = (size_t)width * height * 3 / 4;

		if( m && Q_strnicmp( m + 7, "w_", 2 ) && Q_strnicmp( m + 7, "p_", 2 )
			&& gc_mdl_extra + extra <= GC_MDL_FULLRES_EXTRA && SYS_GetArena1Size() > GC_MDL_FULLRES_FREE )
		{
			gc_mdl_extra += extra;
			picmip = 0;
		}
	}
	// world textures: full resolution, stored as 8-bit indices + palette (GL_UploadGC8),
	// which costs what the halved 16-bit copy cost before, times two
	if( Q_stristr( tex->name, ".mip" ) && !FBitSet( tex->flags, TF_NOMIPMAP ))
		picmip = 0;
	if( picmip > 0 && ( !FBitSet( tex->flags, TF_NOMIPMAP | TF_KEEP_SOURCE ) || FBitSet( tex->flags, TF_SKYSIDE ) || Q_stristr( tex->name, ".mdl" )))
#else
	if( picmip > 0 && ( !FBitSet( tex->flags, TF_NOMIPMAP | TF_SKYSIDE | TF_KEEP_SOURCE ) || Q_stristr( tex->name, ".mdl" )))
#endif
	{
#if XASH_GAMECUBE
		// The surface cache draws 16-texel blocks (16 >> mip at lower detail) and
		// reads whole blocks even at the right/bottom edge. A texture narrower than
		// 16 (a 16-wide light strip halved to 8) has 1-texel mips, so those blocks
		// ran past the row and, on the last row, past the allocation: random heap
		// bytes drawn as rainbow speckles. Only halve while the result stays >= 16.
		while( picmip > 0 && width >= 32 && height >= 32 )
#else
		while( picmip > 0 && width >= 16 && height >= 16 )
#endif
		{
			width >>= 1;
			height >>= 1;
			picmip--;
		}
	}

	if( width > maxTextureSize || height > maxTextureSize || depth > maxDepthSize )
	{
		while( width > maxTextureSize || height > maxTextureSize )
		{
			width >>= 1;
			height >>= 1;
		}
	}

	// set the texture dimensions
	tex->width = Q_max( 1, width );
	tex->height = Q_max( 1, height );
	tex->depth = Q_max( 1, depth );
}

/*
=================
GL_BuildMipMap

Operates in place, quartering the size of the texture
=================
*/
#if XASH_GAMECUBE
static qboolean gc_mip_keepdark; // set by GL_UploadTexture for world (*.mip) textures
#endif
static void GL_BuildMipMap( byte *in, int srcWidth, int srcHeight, int srcDepth, int flags )
{
	byte   *out = in;
	int    instride = ALIGN( srcWidth * 4, 1 );
	vec3_t normal;

	if( !in )
		return;

	int mipWidth = Q_max( 1, ( srcWidth >> 1 ));
	int mipHeight = Q_max( 1, ( srcHeight >> 1 ));
	int outpadding = ALIGN( mipWidth * 4, 1 ) - mipWidth * 4;

	if( FBitSet( flags, TF_ALPHACONTRAST ))
	{
		memset( in, mipWidth, mipWidth * mipHeight * 4 );
		return;
	}

	// move through all layers
	for( int z = 0; z < srcDepth; z++ )
	{
		if( FBitSet( flags, TF_NORMALMAP ))
		{
			for( int y = 0; y < mipHeight; y++, in += instride * 2, out += outpadding )
			{
				byte *next = ((( y << 1 ) + 1 ) < srcHeight ) ? ( in + instride ) : in;
				for( int x = 0, row = 0; x < mipWidth; x++, row += 8, out += 4 )
				{
					if((( x << 1 ) + 1 ) < srcWidth )
					{
						normal[0] = MAKE_SIGNED( in[row + 0] ) + MAKE_SIGNED( in[row + 4] )
							    + MAKE_SIGNED( next[row + 0] ) + MAKE_SIGNED( next[row + 4] );
						normal[1] = MAKE_SIGNED( in[row + 1] ) + MAKE_SIGNED( in[row + 5] )
							    + MAKE_SIGNED( next[row + 1] ) + MAKE_SIGNED( next[row + 5] );
						normal[2] = MAKE_SIGNED( in[row + 2] ) + MAKE_SIGNED( in[row + 6] )
							    + MAKE_SIGNED( next[row + 2] ) + MAKE_SIGNED( next[row + 6] );
					}
					else
					{
						normal[0] = MAKE_SIGNED( in[row + 0] ) + MAKE_SIGNED( next[row + 0] );
						normal[1] = MAKE_SIGNED( in[row + 1] ) + MAKE_SIGNED( next[row + 1] );
						normal[2] = MAKE_SIGNED( in[row + 2] ) + MAKE_SIGNED( next[row + 2] );
					}

					if( !VectorNormalizeLength( normal ))
						VectorSet( normal, 0.5f, 0.5f, 1.0f );

					out[0] = (byte)( 128 + (int)( 127.0f * normal[0] ));
					out[1] = (byte)( 128 + (int)( 127.0f * normal[1] ));
					out[2] = (byte)( 128 + (int)( 127.0f * normal[2] ));
					out[3] = 255;
				}
			}
		}
		else
		{
			for( int y = 0; y < mipHeight; y++, in += instride * 2, out += outpadding )
			{
				byte *next = ((( y << 1 ) + 1 ) < srcHeight ) ? ( in + instride ) : in;
				for( int x = 0, row = 0; x < mipWidth; x++, row += 8, out += 4 )
				{
#if XASH_GAMECUBE
					if((( x << 1 ) + 1 ) < srcWidth )
					{
						// masked ('{') textures: weight colour by coverage. A transparent
						// texel's RGB is hidden filler; averaged in, it painted cable
						// bundles and grates red/cyan at a distance.
						const uint a0 = in[row + 3], a1 = in[row + 7], a2 = next[row + 3], a3 = next[row + 7];
						const uint as = a0 + a1 + a2 + a3;

						if( as && as < 4U * 255U && FBitSet( flags, TF_HAS_ALPHA ))
						{
							for( int c = 0; c < 3; c++ )
								out[c] = (byte)(( in[row + c] * a0 + in[row + 4 + c] * a1 + next[row + c] * a2 + next[row + 4 + c] * a3 + as / 2 ) / as );
							out[3] = (byte)( as >> 2 );
							continue;
						}
						// World textures: a thin straight dark line (wall panel seams, 1-2
						// texels in the source) averaged into its block faded to mid grey when
						// the texture was halved or mipped; GL shows it black up close. When a
						// whole row pair or column pair of the block is dark and the other pair
						// clearly brighter, keep the dark pair. Single specks and diagonal
						// stripes (hazard borders) still average.
						if( gc_mip_keepdark && ( as == 4U * 255U || !FBitSet( flags, TF_HAS_ALPHA )))
						{
							const byte *t4[4] = { in + row, in + row + 4, next + row, next + row + 4 };
							static const int pr[4][4] = { { 0, 1, 2, 3 }, { 2, 3, 0, 1 }, { 0, 2, 1, 3 }, { 1, 3, 0, 2 } };
							int l4[4], k;

							for( k = 0; k < 4; k++ )
								l4[k] = ( t4[k][0] * 77 + t4[k][1] * 150 + t4[k][2] * 29 ) >> 8;
							for( k = 0; k < 4; k++ )
							{
								const int d0 = pr[k][0], d1 = pr[k][1], b0 = pr[k][2], b1 = pr[k][3];
								const int dmax = Q_max( l4[d0], l4[d1] ), bmin = Q_min( l4[b0], l4[b1] );

								if( dmax < 80 && bmin - dmax > 30 )
									break;
							}
							if( k < 4 )
							{
								const byte *p0 = t4[pr[k][0]], *p1 = t4[pr[k][1]];

								out[0] = ( p0[0] + p1[0] ) >> 1;
								out[1] = ( p0[1] + p1[1] ) >> 1;
								out[2] = ( p0[2] + p1[2] ) >> 1;
								out[3] = 255;
								continue;
							}
						}
					}
#endif
					if((( x << 1 ) + 1 ) < srcWidth )
					{
						out[0] = ( in[row + 0] + in[row + 4] + next[row + 0] + next[row + 4] ) >> 2;
						out[1] = ( in[row + 1] + in[row + 5] + next[row + 1] + next[row + 5] ) >> 2;
						out[2] = ( in[row + 2] + in[row + 6] + next[row + 2] + next[row + 6] ) >> 2;
						out[3] = ( in[row + 3] + in[row + 7] + next[row + 3] + next[row + 7] ) >> 2;
					}
					else
					{
						out[0] = ( in[row + 0] + next[row + 0] ) >> 1;
						out[1] = ( in[row + 1] + next[row + 1] ) >> 1;
						out[2] = ( in[row + 2] + next[row + 2] ) >> 1;
						out[3] = ( in[row + 3] + next[row + 3] ) >> 1;
					}
				}
			}
		}
	}
}


#if XASH_GAMECUBE
/*
===============
GL_UploadGC8

World textures come from 8-bit WAD/BSP miptex, so they have at most 256 colours:
keep them at full resolution as byte indices into a per-texture pixel_t palette
(half the memory of 16-bit texels; the surface cache builder looks the palette up).
The smaller mips pick, of each 2x2 block, the texel nearest the block's average
colour (no new colours, so no palette search). Returns false (caller falls back to
16-bit) when the texture has more than 256 distinct texels.
===============
*/
static qboolean GL_UploadGC8( image_t *tex, rgbdata_t *pic, const byte *data, const byte *tab, int mipCount )
{
	const uint w0 = tex->width, h0 = tex->height;
	const qboolean hasalpha = FBitSet( tex->flags, TF_HAS_ALPHA ) != 0;
	const qboolean masked = hasalpha && !sw_noalphabrushes.value && FBitSet( pic->flags, IMAGE_ONEBIT_ALPHA );
	uint     keys[512];
	byte     slot[512];
	pixel_t  pal[512];
	byte     prgb[256][3];
	uint     n, base;
	byte     *idx;
	qboolean fresh;

	if( pic->depth > 1 || w0 < 1 || h0 < 1 )
		return false;

	idx = (byte *)Mem_Malloc( r_temppool, w0 * h0 );
	fresh = gc_openpal[hasalpha].blk == NULL;
retry:
	if( fresh )
	{
		memset( keys, 0, sizeof( keys ));
		n = 0;
	}
	else
	{
		n = gc_openpal[hasalpha].n;
		memcpy( keys, gc_openpal[hasalpha].keys, sizeof( keys ));
		memcpy( slot, gc_openpal[hasalpha].slot, sizeof( slot ));
		memcpy( prgb, gc_openpal[hasalpha].rgb, n * 3 );
		memcpy( pal, gc_openpal[hasalpha].blk->pal, n * sizeof( pixel_t ));
		if( hasalpha )
			memcpy( pal + 256, gc_openpal[hasalpha].blk->pal + 256, n * sizeof( pixel_t ));
	}
	base = n;

	for( uint i = 0; i < w0 * h0; i++ )
	{
		const byte *p = data + i * 4;
		const uint r = tab[p[0]], g = GC_G5TO6( tab[p[1]] ), b = tab[p[2]];
		const uint major = ((( r >> 2 ) & MASK( 3 )) << 5 ) | (((( g >> 3 ) & MASK( 3 )) << 2 )) | ((( b >> 3 ) & MASK( 2 )));
		const uint minor = MOVE_BIT( r, 1, 5 ) | MOVE_BIT( r, 0, 2 ) | MOVE_BIT( g, 2, 7 ) | MOVE_BIT( g, 1, 4 ) | MOVE_BIT( g, 0, 1 ) | MOVE_BIT( b, 2, 6 ) | MOVE_BIT( b, 1, 3 ) | MOVE_BIT( b, 0, 0 );
		const uint px = ( major << 8 ) | ( minor & 0xFF );
		const uint a3 = hasalpha ? p[3] * 8 / 256 : 7;
		const qboolean cut = masked && p[3] < 128;
		const uint key = 0x80000000U | ( cut ? 1U << 20 : 0 ) | ( a3 << 16 ) | px;
		uint h;

		for( h = (( key * 40503U ) >> 7 ) & 511; keys[h] && keys[h] != key; h = ( h + 1 ) & 511 )
			;
		if( !keys[h] )
		{
			if( n == 256 )
			{
				if( !fresh )
				{
					fresh = true; // does not fit the open palette: start a new one
					goto retry;
				}
				Mem_Free( idx );
				return false;
			}
			keys[h] = key;
			slot[h] = (byte)n;
			pal[n] = cut ? TRANSPARENT_COLOR : (pixel_t)px;
			pal[256 + n] = (pixel_t)(( px >> 3 ) | ( a3 << ( 16 - 3 )));
			prgb[n][0] = p[0];
			prgb[n][1] = p[1];
			prgb[n][2] = p[2];
			n++;
		}
		idx[i] = slot[h];
	}

	// commit: append the new entries to the open (or a fresh) shared palette
	{
		gcpalblk_t *blk;

		if( fresh )
		{
			if( gc_openpal[hasalpha].blk )
				GL_GCPalRelease( gc_openpal[hasalpha].blk->pal );
			gc_openpal[hasalpha].blk = GL_GCPalAlloc( hasalpha );
		}
		blk = gc_openpal[hasalpha].blk;
		memcpy( blk->pal + base, pal + base, ( n - base ) * sizeof( pixel_t ));
		if( hasalpha )
			memcpy( blk->pal + 256 + base, pal + 256 + base, ( n - base ) * sizeof( pixel_t ));
		memcpy( gc_openpal[hasalpha].keys, keys, sizeof( keys ));
		memcpy( gc_openpal[hasalpha].slot, slot, sizeof( slot ));
		memcpy( gc_openpal[hasalpha].rgb, prgb, n * 3 );
		gc_openpal[hasalpha].n = n;
		blk->refs++;
		tex->gcpal = blk->pal;
		tex->gcapal = hasalpha ? blk->pal + 256 : NULL;
	}
	tex->pixels[0] = (pixel_t *)idx;
	tex->gc8 = idx;
	tex->size += w0 * h0;
	tex->numMips = 1;

	for( uint j = 1; j < (uint)mipCount; j++ )
	{
		const uint pw = Q_max( 1, w0 >> ( j - 1 )), ph = Q_max( 1, h0 >> ( j - 1 ));
		const uint w = Q_max( 1, w0 >> j ), h = Q_max( 1, h0 >> j );
		const byte *src = (const byte *)tex->pixels[j - 1];
		byte *dst = (byte *)Mem_Malloc( r_temppool, w * h );

		for( uint y = 0; y < h; y++ )
		{
			const uint y0 = Q_min( y * 2, ph - 1 ), y1 = Q_min( y * 2 + 1, ph - 1 );

			for( uint x = 0; x < w; x++ )
			{
				const uint x0 = Q_min( x * 2, pw - 1 ), x1 = Q_min( x * 2 + 1, pw - 1 );
				const byte c[4] = { src[y0 * pw + x0], src[y0 * pw + x1], src[y1 * pw + x0], src[y1 * pw + x1] };
				int sum[3] = { 0, 0, 0 }, opaque = 0, best = c[0], bestd = 0x7fffffff;

				for( int k = 0; k < 4; k++ )
				{
					if( pal[c[k]] == TRANSPARENT_COLOR )
						continue;
					sum[0] += prgb[c[k]][0];
					sum[1] += prgb[c[k]][1];
					sum[2] += prgb[c[k]][2];
					opaque++;
				}
				// mostly see-through stays see-through (as the 16-bit path's alpha < 96)
				if( opaque > 1 )
				{
					for( int k = 0; k < 4; k++ )
					{
						int d, dr, dg, db;

						if( pal[c[k]] == TRANSPARENT_COLOR )
							continue;
						dr = prgb[c[k]][0] * opaque - sum[0];
						dg = prgb[c[k]][1] * opaque - sum[1];
						db = prgb[c[k]][2] * opaque - sum[2];
						d = dr * dr * 3 + dg * dg * 4 + db * db * 2;
						if( d < bestd )
							bestd = d, best = c[k];
					}
				}
				else
				{
					for( int k = 0; k < 4; k++ )
						if(( pal[c[k]] == TRANSPARENT_COLOR ) == ( opaque < 1 || masked ))
							best = c[k];
				}
				dst[y * w + x] = (byte)best;
			}
		}
		tex->pixels[j] = (pixel_t *)dst;
		tex->size += w * h;
		tex->numMips++;
	}
	return true;
}

/*
===============
GL_GCSkinView

The polyset drawers read 8-bit skins. Images uploaded 16-bit (generated textures,
TGAs, more than 256 colours) get an 8-bit copy the first time they are bound: exact
when they have at most 256 distinct texels, else RGB332 (the pixel_t high byte).
===============
*/
static void GL_GCSkinView( image_t *image )
{
	const uint     count = (uint)image->width * image->height;
	const qboolean hasalpha = image->alpha_pixels != NULL;
	uint           keys[512], n = 0;
	byte           slot[512];

	if( image->gc8 || !image->pixels[0] || !count )
		return;

	image->gc8 = (byte *)Mem_Malloc( r_temppool, count );
	if( !image->gcpal )
		image->gcpal = GL_GCPalAlloc( true )->pal;
	if( hasalpha )
		image->gcapal = image->gcpal + 256;
	memset( keys, 0, sizeof( keys ));

	for( uint i = 0; i < count; i++ )
	{
		const uint px = image->pixels[0][i];
		const uint ap = hasalpha ? image->alpha_pixels[i] : 0;
		const uint key = 0x80000000U | ( ap & 0xE000 ) << 3 | px;
		uint h;

		for( h = (( key * 40503U ) >> 7 ) & 511; keys[h] && keys[h] != key; h = ( h + 1 ) & 511 )
			;
		if( !keys[h] )
		{
			if( n == 256 )
				break;
			keys[h] = key;
			slot[h] = (byte)n;
			image->gcpal[n] = (pixel_t)px;
			image->gcpal[256 + n] = (pixel_t)ap;
			n++;
		}
		image->gc8[i] = slot[h];
	}
	if( n == 256 && count > 256 )
	{
		// too many colours: RGB332, opaque
		for( uint c = 0; c < 256; c++ )
		{
			image->gcpal[c] = (pixel_t)(( c << 8 ) | 0x92 );
			image->gcpal[256 + c] = (pixel_t)((( c << 8 ) | 0x92 ) >> 3 | 0xE000 );
		}
		for( uint i = 0; i < count; i++ )
			image->gc8[i] = image->pixels[0][i] == TRANSPARENT_COLOR ? 0 : image->pixels[0][i] >> 8;
	}
}
#endif

/*
===============
GL_UploadTexture

upload texture into video memory
===============
*/
static qboolean GL_UploadTexture( image_t *tex, rgbdata_t *pic )
{
	byte     *data;
	qboolean normalMap = false;

	tex->fogParams[0] = pic->fogParams[0];
	tex->fogParams[1] = pic->fogParams[1];
	tex->fogParams[2] = pic->fogParams[2];
	tex->fogParams[3] = pic->fogParams[3];
	GL_SetTextureDimensions( tex, pic->width, pic->height, pic->depth );

	// gEngfuncs.Con_Printf("%s %d %d\n", tex->name, tex->width, tex->height );

	if( !pic->buffer )
		return true;

#if XASH_GAMECUBE
	// a re-upload (GL_ProcessTexture: player colours) replaced the buffers and leaked the old ones
	if( tex->gc8 && !GC_IMAGE_IS8( tex ))
		Mem_Free( tex->gc8 );
	for( int i = 0; i < 4; i++ )
		if( tex->pixels[i] )
			Mem_Free( tex->pixels[i] ), tex->pixels[i] = NULL;
	if( tex->alpha_pixels )
		Mem_Free( tex->alpha_pixels ), tex->alpha_pixels = NULL;
	GL_GCPalRelease( tex->gcpal );
	tex->gcpal = tex->gcapal = NULL;
	tex->gc8 = NULL;
	tex->numMips = 0;
	tex->size = 0;
#endif

	byte *buf = pic->buffer;

	int mipCount = 4;

#if XASH_GAMECUBE
	// 24 MB MEM1: only the surface cache (r_surf.c, world/brush faces) samples
	// pixels[1..3]. Studio skins, sprites, sky, water and 2D pics all read
	// pixels[0], so their mips are dead weight (a third of the image). World
	// textures are always "*.mip"; anything not positively identified keeps
	// all four levels, so the output is unchanged.
	{
		const char *ext = COM_FileExtension( tex->name );

		if( FBitSet( tex->flags, TF_NOMIPMAP ) || !Q_stricmp( ext, "mdl" ) || !Q_stricmp( ext, "spr" ))
			mipCount = 1;
	}
#endif

	// NOTE: only single uncompressed textures can be resamples, no mips, no layers, no sides
#if XASH_GAMECUBE
	gc_mip_keepdark = Q_stristr( tex->name, ".mip" ) != NULL;
	{
		// r_picmip: halve with the mip builder (keeps thin dark lines, see above)
		// instead of the bilinear resampler, which washed them out
		int w = pic->width, h = pic->height;

		while( pic->depth <= 1 && w >= tex->width * 2 && h >= tex->height * 2 && w > 1 && h > 1 )
		{
			GL_BuildMipMap( buf, w, h, 1, tex->flags );
			w >>= 1;
			h >>= 1;
		}
		if( w != tex->width || h != tex->height )
			data = GL_ResampleTexture( buf, w, h, tex->width, tex->height, normalMap );
		else
			data = buf;
	}
#else
	if((( pic->width != tex->width ) || ( pic->height != tex->height )))
		data = GL_ResampleTexture( buf, pic->width, pic->height, tex->width, tex->height, normalMap );
	else
		data = buf;
#endif

	// mips will be auto-generated if desired
#if XASH_GAMECUBE
	static byte gc_q5[256], gc_q5_2d[256], gc_q5_lin[256];
	static const byte *gc_q5_gamma = NULL;

	if( gc_q5_gamma != tr.texgammatable ) // once (Gekko has no fast powf)
	{
		for( int v = 0; v < 256; v++ )
			gc_q5[v] = (byte)Q_min( 31, (int)( GC_TVCurve( TextureToGamma( v ) / 255.0f ) * 31.0f + 0.5f )); // 32 wrapped red to 0: white -> cyan
		gc_q5_gamma = tr.texgammatable;
		for( int v = 0; v < 256; v++ )
			gc_q5_2d[v] = (byte)Q_min( 31, (int)( GC_TVCurve( v / 255.0f ) * 31.0f + 0.5f ));
		for( int v = 0; v < 256; v++ )
			gc_q5_lin[v] = (byte)(( v * 31 + 127 ) / 255 );
	}

	// menu art (gfx/shell, resource/): no texgamma, but the same TV curve as the rest
	// of the picture. Without it the menu matched PC on a monitor (Dolphin) and looked
	// far too dark on a real TV.
	const byte *gc_tab = ( !Q_strnicmp( tex->name, "gfx/shell", 9 ) || !Q_strnicmp( tex->name, "resource/", 9 )) ? gc_q5_2d : gc_q5;
	// HUD sprites are drawn additively over the picture, and their palettes already went
	// through texgamma in the engine (#texgamma.pal). Texgamma again plus the TV lift took
	// the icons' dark-grey backgrounds to ~40 % grey: every weapon icon in the selection
	// menu showed as a filled orange box. Straight 8 -> 5 bits keeps those darks faint, as on PC.
	// Near-black still drew a faint box: tinting (vid.modmap, 3 bits a channel) rounds a dim
	// grey's green to 0 but not its red, so it came out pink. Those texels add next to nothing
	// on PC: make them black.
	if( !Q_strnicmp( tex->name, "#HUD/", 5 ))
	{
		byte *p = (byte *)data;

		gc_tab = gc_q5_lin;
		for( uint i = 0; i < (uint)tex->width * tex->height; i++, p += 4 )
			if( p[0] < 72 && p[1] < 72 && p[2] < 72 )
				p[0] = p[1] = p[2] = 0;
	}

	// Black wall stripes (out_wall8's cable band and other dark detail) must read as plain
	// black/grey, as on PC: world textures go fully neutral for out_wall8 and for every
	// dark texel (luma < 70), so no dark texel carries colour; bright coloured texels
	// (lights, signs) are untouched.
	if( Q_stristr( tex->name, ".mip" ))
	{
		const qboolean all = Q_stristr( tex->name, "out_wall8" ) != NULL;
		byte *p = (byte *)data;

		for( uint i = 0; i < (uint)tex->width * tex->height; i++, p += 4 )
		{
			const int l = ( p[0] * 77 + p[1] * 150 + p[2] * 29 + 128 ) >> 8;

			if( all || l < 70 )
				p[0] = p[1] = p[2] = (byte)l;
		}
	}

	// 8-bit + palette whenever the image has at most 256 distinct texels: world textures,
	// studio skins, sprites, 2D pics. Not water (the turbulent spans), decals (drawn into
	// the surface cache) or the sky faces (r_edge.c): those readers take 16-bit texels.
	if( !FBitSet( tex->flags, TF_DECAL | TF_SKYSIDE ) && !Q_strstr( tex->name, ":!" ) && !Q_strstr( tex->name, ":*" )
		&& GL_UploadGC8( tex, pic, data, gc_tab, mipCount ))
	{
		return true;
	}
#endif
	for( uint j = 0; j < mipCount; j++ )
	{
		uint   width = Q_max( 1, ( tex->width >> j ));
		uint   height = Q_max( 1, ( tex->height >> j ));
		size_t texsize = GL_CalcTextureSize( width, height, tex->depth );

		// increase size to workaround triangle renderer bugs
		// it seems to assume memory readable. maybe it was pointed to WAD?
		tex->pixels[j] = (pixel_t *)Mem_Calloc( r_temppool, width * height * sizeof( pixel_t ));

		if( j == 0 && tex->flags & TF_HAS_ALPHA )
			tex->alpha_pixels = (pixel_t *)Mem_Calloc( r_temppool, width * height * sizeof( pixel_t ));

		for( uint i = 0; i < height * width; i++ )
		{
			unsigned int r, g, b, major, minor;
#if XASH_GAMECUBE
			// HL texgamma and the TV curve (GC_TVCurve) on the 8-bit source, then one
			// 5-bit code per channel, green expanded from it: grey stays exactly grey
			r = gc_tab[data[i * 4 + 0]];
			g = GC_G5TO6( gc_tab[data[i * 4 + 1]] );
			b = gc_tab[data[i * 4 + 2]];
#else
			// seems to look better
			r = data[i * 4 + 0] * BIT( 5 ) / 256;
			g = data[i * 4 + 1] * BIT( 6 ) / 256;
			b = data[i * 4 + 2] * BIT( 5 ) / 256;
#endif

			// 565 to 332
			major = ((( r >> 2 ) & MASK( 3 )) << 5 ) | (((( g >> 3 ) & MASK( 3 )) << 2 )) | ((( b >> 3 ) & MASK( 2 )));

			// save minor GBRGBRGB
			minor = MOVE_BIT( r, 1, 5 ) | MOVE_BIT( r, 0, 2 ) | MOVE_BIT( g, 2, 7 ) | MOVE_BIT( g, 1, 4 ) | MOVE_BIT( g, 0, 1 ) | MOVE_BIT( b, 2, 6 ) | MOVE_BIT( b, 1, 3 ) | MOVE_BIT( b, 0, 0 );

			tex->pixels[j][i] = major << 8 | ( minor & 0xFF );
			if( j == 0 && tex->alpha_pixels )
			{
				unsigned int alpha = ( data[i * 4 + 3] * 8 / 256 ) << ( 16 - 3 );
				tex->alpha_pixels[i] = ( tex->pixels[j][i] >> 3 ) | alpha;
				if( !sw_noalphabrushes.value && data[i * 4 + 3] < 128 && FBitSet( pic->flags, IMAGE_ONEBIT_ALPHA ))
					tex->pixels[j][i] = TRANSPARENT_COLOR;         // 0000 0011 0100 1001;
			}
#if XASH_GAMECUBE
			// ...and in every smaller mip too (upstream only did mip 0, so distant
			// masked textures drew their hidden filler colour as coloured specks)
			else if( j > 0 && FBitSet( tex->flags, TF_HAS_ALPHA ) && !sw_noalphabrushes.value
				&& data[i * 4 + 3] < 96 && FBitSet( pic->flags, IMAGE_ONEBIT_ALPHA ))
				tex->pixels[j][i] = TRANSPARENT_COLOR;
#endif

		}

		if( mipCount > 1 )
			GL_BuildMipMap( data, width, height, tex->depth, tex->flags );

		tex->size += texsize;
		tex->numMips++;
	}

	return true;
}

/*
===============
GL_ProcessImage

do specified actions on pixels
===============
*/
static void GL_ProcessImage( image_t *tex, rgbdata_t *pic )
{
	uint img_flags = 0;

	// force upload texture as RGB or RGBA (detail textures requires this)
	if( tex->flags & TF_FORCE_COLOR )
		pic->flags |= IMAGE_HAS_COLOR;
	if( pic->flags & IMAGE_HAS_ALPHA )
		tex->flags |= TF_HAS_ALPHA;

	if( ImageCompressed( pic->type ))
	{
		if( !pic->numMips )
			tex->flags |= TF_NOMIPMAP; // disable mipmapping by user request

		// clear all the unsupported flags
		tex->flags &= ~TF_KEEP_SOURCE;
	}
	else
	{
		// copy flag about luma pixels
		if( pic->flags & IMAGE_HAS_LUMA )
			tex->flags |= TF_HAS_LUMA;

		if( pic->flags & IMAGE_QUAKEPAL )
			tex->flags |= TF_QUAKEPAL;

		// create luma texture from quake texture
		if( tex->flags & TF_MAKELUMA )
		{
			img_flags |= IMAGE_MAKE_LUMA;
			tex->flags &= ~TF_MAKELUMA;
		}

		if( !FBitSet( tex->flags, TF_IMG_UPLOADED ) && FBitSet( tex->flags, TF_KEEP_SOURCE ))
			tex->original = gEngfuncs.FS_CopyImage( pic ); // because current pic will be expanded to rgba

		// we need to expand image into RGBA buffer
		if( pic->type == PF_INDEXED_24 || pic->type == PF_INDEXED_32 )
			img_flags |= IMAGE_FORCE_RGBA;

		if( FBitSet( tex->flags, TF_LUMINANCE ))
			ClearBits( pic->flags, IMAGE_HAS_COLOR );
	}
}

/*
================
GL_CheckTexName
================
*/
static qboolean GL_CheckTexName( const char *name )
{
	if( COM_StringEmptyOrNULL( name ))
		return false;

	int len = Q_strlen( name );

	// because multi-layered textures can exceed name string
	if( len >= sizeof( r_images->name ))
	{
		gEngfuncs.Con_Printf( S_ERROR "%s: too long name %s (%d)\n", __func__, name, len );
		return false;
	}

	return true;
}

/*
================
GL_TextureForName
================
*/
static image_t *GL_TextureForName( const char *name )
{
	// find the texture in array
	uint hash = COM_HashKey( name, TEXTURES_HASH_SIZE );

	for( image_t *tex = r_imagesHashTable[hash]; tex != NULL; tex = tex->nextHash )
	{
		if( !Q_stricmp( tex->name, name ))
			return tex;
	}

	return NULL;
}

/*
================
GL_AllocTexture
================
*/
static image_t *GL_AllocTexture( const char *name, texFlags_t flags )
{
	image_t *tex;
	uint    i;

	// find a free texture_t slot
	for( i = 0, tex = r_images; i < r_numImages; i++, tex++ )
		if( !tex->name[0] )
			break;

	if( i == r_numImages )
	{
		if( r_numImages == MAX_TEXTURES )
			gEngfuncs.Host_Error( "%s: MAX_TEXTURES limit exceeds\n", __func__ );
		r_numImages++;
	}

	tex = &r_images[i];

	// copy initial params
	Q_strncpy( tex->name, name, sizeof( tex->name ));

	// tex->texnum = i; // texnum is used for fast acess into gl_textures array too
	tex->flags = flags;

	// add to hash table
	tex->hashValue = COM_HashKey( name, TEXTURES_HASH_SIZE );
	tex->nextHash = r_imagesHashTable[tex->hashValue];
	r_imagesHashTable[tex->hashValue] = tex;

	return tex;
}

/*
================
GL_DeleteTexture
================
*/
static void GL_DeleteTexture( image_t *tex )
{
	// already freed?
	if( !tex->pixels[0] )
		return;

	// debug
	if( !tex->name[0] )
	{
		gEngfuncs.Con_Printf( S_ERROR "%s: trying to free unnamed texture\n", __func__ );
		return;
	}

	// remove from hash table
	image_t **prev = &r_imagesHashTable[tex->hashValue];

	while( 1 )
	{
		image_t *cur = *prev;
		if( !cur )
			break;

		if( cur == tex )
		{
			*prev = cur->nextHash;
			break;
		}
		prev = &cur->nextHash;
	}

	// release source
	if( tex->original )
		gEngfuncs.FS_FreeImage( tex->original );

#if XASH_GAMECUBE
	if( tex->gc8 && !GC_IMAGE_IS8( tex ))
		Mem_Free( tex->gc8 );
	GL_GCPalRelease( tex->gcpal );
#endif
	for( int i = 0; i < 4; i++ )
		if( tex->pixels[i] )
			Mem_Free( tex->pixels[i] );
	if( tex->alpha_pixels )
		Mem_Free( tex->alpha_pixels );

	memset( tex, 0, sizeof( *tex ));
}

/*
================
GL_UpdateTexSize

recalc image room
================
*/
void GAME_EXPORT GL_UpdateTexSize( int texnum, int width, int height, int depth )
{
	if( texnum <= 0 || texnum >= MAX_TEXTURES )
		return;

	image_t *tex = &r_images[texnum];
	int     numSides = FBitSet( tex->flags, TF_CUBEMAP ) ? 6 : 1;
	GL_SetTextureDimensions( tex, width, height, depth );
	tex->size = 0; // recompute now

	for( int i = 0; i < numSides; i++ )
	{
		for( int j = 0; j < Q_max( 1, tex->numMips ); j++ )
		{
			width = Q_max( 1, ( tex->width >> j ));
			height = Q_max( 1, ( tex->height >> j ));
			int texsize = GL_CalcTextureSize( width, height, tex->depth );
			tex->size += texsize;
		}
	}
}

/*
================
GL_LoadTexture
================
*/
int GAME_EXPORT GL_LoadTexture( const char *name, const byte *buf, size_t size, int flags )
{
	image_t *tex;
	uint    picFlags = 0;

	if( !GL_CheckTexName( name ))
		return 0;

	// see if already loaded
	if(( tex = GL_TextureForName( name )))
		return( tex - r_images );

	if( FBitSet( flags, TF_NOFLIP_TGA ))
		SetBits( picFlags, IL_DONTFLIP_TGA );

	if( FBitSet( flags, TF_KEEP_SOURCE ) && !FBitSet( flags, TF_EXPAND_SOURCE ))
		SetBits( picFlags, IL_KEEP_8BIT );

	// set some image flags
	gEngfuncs.Image_SetForceFlags( picFlags );

	rgbdata_t *pic = gEngfuncs.FS_LoadImage( name, buf, size );
	if( !pic )
		return 0;    // couldn't loading image

	// allocate the new one
	tex = GL_AllocTexture( name, flags );
	GL_ProcessImage( tex, pic );

	if( !GL_UploadTexture( tex, pic ))
	{
		memset( tex, 0, sizeof( image_t ));
		gEngfuncs.FS_FreeImage( pic ); // release source texture
		return 0;
	}

	gEngfuncs.FS_FreeImage( pic ); // release source texture

	// NOTE: always return texnum as index in array or engine will stop work !!!
	return tex - r_images;
}

/*
================
GL_LoadTextureArray
================
*/
int GAME_EXPORT GL_LoadTextureArray( const char **names, int flags )
{
	return 0;
}

/*
================
GL_LoadTextureFromBuffer
================
*/
int GAME_EXPORT GL_LoadTextureFromBuffer( const char *name, rgbdata_t *pic, texFlags_t flags, qboolean update )
{
	image_t *tex;

	if( !GL_CheckTexName( name ))
		return 0;

	// see if already loaded
	if(( tex = GL_TextureForName( name )) && !update )
		return( tex - r_images );

	// couldn't loading image
	if( !pic )
		return 0;

	if( update )
	{
		if( tex == NULL )
			gEngfuncs.Host_Error( "%s: couldn't find texture %s for update\n", __func__, name );
		SetBits( tex->flags, flags );
	}
	else
	{
		// allocate the new one
		tex = GL_AllocTexture( name, flags );
	}

	GL_ProcessImage( tex, pic );
	if( !GL_UploadTexture( tex, pic ))
	{
		memset( tex, 0, sizeof( image_t ));
		return 0;
	}

	return( tex - r_images );
}

/*
================
GL_CreateTexture

creates texture from buffer
================
*/
int GAME_EXPORT GL_CreateTexture( const char *name, int width, int height, const void *buffer, texFlags_t flags )
{
	int       datasize = 1;
	rgbdata_t r_empty;

	if( FBitSet( flags, TF_ARB_16BIT ))
		datasize = 2;
	else if( FBitSet( flags, TF_ARB_FLOAT ))
		datasize = 4;

	memset( &r_empty, 0, sizeof( r_empty ));
	r_empty.width = width;
	r_empty.height = height;
	r_empty.type = PF_RGBA_32;
	r_empty.size = r_empty.width * r_empty.height * datasize * 4;
	r_empty.buffer = (byte *)buffer;

	// clear invalid combinations
	ClearBits( flags, TF_TEXTURE_3D );

	// if image not luminance and not alphacontrast it will have color
	if( !FBitSet( flags, TF_LUMINANCE ) && !FBitSet( flags, TF_ALPHACONTRAST ))
		SetBits( r_empty.flags, IMAGE_HAS_COLOR );

	if( FBitSet( flags, TF_HAS_ALPHA ))
		SetBits( r_empty.flags, IMAGE_HAS_ALPHA );

	if( FBitSet( flags, TF_CUBEMAP ))
	{
		return 0;
	}

	int texnum = GL_LoadTextureInternal( name, &r_empty, flags );

	if( !Q_strcmp( name, REF_DEFAULT_TEXTURE ))
		tr.defaultTexture = texnum;
	else if( !Q_strcmp( name, REF_PARTICLE_TEXTURE ))
		tr.particleTexture = texnum;
	else if( !Q_strcmp( name, REF_WHITE_TEXTURE ))
		tr.whiteTexture = texnum;
	else if( !Q_strcmp( name, REF_GRAY_TEXTURE ))
		tr.grayTexture = texnum;
	else if( !Q_strcmp( name, REF_BLACK_TEXTURE ))
		tr.blackTexture = texnum;

	return texnum;
}

/*
================
GL_CreateTextureArray

creates texture array from buffer
================
*/
int GAME_EXPORT GL_CreateTextureArray( const char *name, int width, int height, int depth, const void *buffer, texFlags_t flags )
{
	return 0;
}

/*
================
GL_FindTexture
================
*/
int GAME_EXPORT GL_FindTexture( const char *name )
{
	image_t *tex;

	if( !GL_CheckTexName( name ))
		return 0;

	// see if already loaded
	if(( tex = GL_TextureForName( name )))
		return( tex - r_images );

	return 0;
}

/*
================
GL_FreeTexture
================
*/
void GAME_EXPORT GL_FreeTexture( unsigned int texnum )
{
	// number 0 it's already freed
	if( texnum <= 0 )
		return;

	GL_DeleteTexture( &r_images[texnum] );
}

/*
================
GL_ProcessTexture
================
*/
void GAME_EXPORT GL_ProcessTexture( int texnum, float gamma, int topColor, int bottomColor )
{
	int flags = 0;

	if( texnum <= 0 || texnum >= MAX_TEXTURES )
		return; // missed image
	image_t *image = &r_images[texnum];

	// select mode
	if( gamma != -1.0f )
	{
		flags = IMAGE_LIGHTGAMMA;
	}
	else if( topColor != -1 && bottomColor != -1 )
	{
		flags = IMAGE_REMAP;
	}
	else
	{
		gEngfuncs.Con_Printf( S_ERROR "%s: bad operation for %s\n", __func__, image->name );
		return;
	}

	if( !image->original )
	{
		gEngfuncs.Con_Printf( S_ERROR "%s: no input data for %s\n", __func__, image->name );
		return;
	}

	if( ImageCompressed( image->original->type ))
	{
		gEngfuncs.Con_Printf( S_ERROR "%s: can't process compressed texture %s\n", __func__, image->name );
		return;
	}

	// all the operations makes over the image copy not an original
	rgbdata_t *pic = gEngfuncs.FS_CopyImage( image->original );

	// we need to expand image into RGBA buffer
	if( pic->type == PF_INDEXED_24 || pic->type == PF_INDEXED_32 )
		flags |= IMAGE_FORCE_RGBA;

	gEngfuncs.Image_Process( &pic, topColor, bottomColor, flags, 0.0f );

	GL_UploadTexture( image, pic );

	gEngfuncs.FS_FreeImage( pic );
}

/*
================
R_TexMemory

return size of all uploaded textures
================
*/
int R_TexMemory( void )
{
	int total = 0;

	for( int i = 0; i < r_numImages; i++ )
		total += r_images[i].size;

	return total;
}

/*
==============================================================================

INTERNAL TEXTURES

==============================================================================
*/
/*
==================
R_InitDlightTexture
==================
*/
void R_InitDlightTexture( void )
{
	rgbdata_t r_image;

	if( tr.dlightTexture != 0 )
		return; // already initialized

	memset( &r_image, 0, sizeof( r_image ));
	r_image.width = BLOCK_SIZE;
	r_image.height = BLOCK_SIZE;
	r_image.flags = IMAGE_HAS_COLOR;
	r_image.type = PF_RGBA_32;
	r_image.size = r_image.width * r_image.height * 4;

	tr.dlightTexture = GL_LoadTextureInternal( "*dlight", &r_image, TF_NOMIPMAP | TF_CLAMP | TF_ATLAS_PAGE );
}

/*
===============
R_TextureList_f
===============
*/
void R_TextureList_f( void )
{
	image_t *image;
	int     i, texCount, bytes = 0;

	gEngfuncs.Con_Printf( "\n" );
	gEngfuncs.Con_Printf( " -id-   -w-  -h-     -size- -fmt- -type- -data-  -encode- -wrap- -depth- -name--------\n" );

	for( i = texCount = 0, image = r_images; i < r_numImages; i++, image++ )
	{
		if( !image->pixels )
			continue;

		bytes += image->size;
		texCount++;

		gEngfuncs.Con_Printf( "%4i: ", i );
		gEngfuncs.Con_Printf( "%4i %4i ", image->width, image->height );
		gEngfuncs.Con_Printf( "%12s ", Q_memprint( image->size ));

		if( image->flags & TF_NORMALMAP )
			gEngfuncs.Con_Printf( "normal  " );
		else
			gEngfuncs.Con_Printf( "diffuse " );

		if( image->flags & TF_CLAMP )
			gEngfuncs.Con_Printf( "clamp  " );
		else if( image->flags & TF_BORDER )
			gEngfuncs.Con_Printf( "border " );
		else
			gEngfuncs.Con_Printf( "repeat " );
		gEngfuncs.Con_Printf( "   %d  ", image->depth );
		gEngfuncs.Con_Printf( "  %s\n", image->name );
	}

	gEngfuncs.Con_Printf( "---------------------------------------------------------\n" );
	gEngfuncs.Con_Printf( "%i total textures\n", texCount );
	gEngfuncs.Con_Printf( "%s total memory used\n", Q_memprint( bytes ));
	gEngfuncs.Con_Printf( "\n" );
}

/*
===============
R_InitImages
===============
*/
void R_InitImages( void )
{
	memset( r_images, 0, sizeof( r_images ));
	memset( r_imagesHashTable, 0, sizeof( r_imagesHashTable ));
	r_numImages = 0;

	// create unused 0-entry
	Q_strncpy( r_images->name, "*unused*", sizeof( r_images->name ));
	r_images->hashValue = COM_HashKey( r_images->name, TEXTURES_HASH_SIZE );
	r_images->nextHash = r_imagesHashTable[r_images->hashValue];
	r_imagesHashTable[r_images->hashValue] = r_images;
	r_numImages = 1;

	// validate cvars

	gEngfuncs.Cmd_AddCommand( "texturelist", R_TextureList_f, "display loaded textures list" );
}

/*
===============
R_ShutdownImages
===============
*/
void R_ShutdownImages( void )
{
	gEngfuncs.Cmd_RemoveCommand( "texturelist" );

	image_t *tex;
	int     i;
	for( i = 0, tex = r_images; i < r_numImages; i++, tex++ )
		GL_DeleteTexture( tex );

	memset( tr.lightmapTextures, 0, sizeof( tr.lightmapTextures ));
	memset( r_imagesHashTable, 0, sizeof( r_imagesHashTable ));
	memset( r_images, 0, sizeof( r_images ));
	r_numImages = 0;
}
