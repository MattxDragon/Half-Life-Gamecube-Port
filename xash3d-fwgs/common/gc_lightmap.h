/*
gc_lightmap.h - GameCube lightmap sample coding

To fit 24 MB of MEM1 a lightmap sample is one uint16 instead of three bytes. It
used to be the r + g + b sum, which threw away the colour of every light (orange
lamps, tinted tunnels, red alarms): surfaces showed their raw texture colour under
white light. Now it is RGB565 of sqrt( channel / 255 ): the colour survives, and
the square-root coding spends the bits where the eye needs them (dark gradients).
*/
#ifndef GC_LIGHTMAP_H
#define GC_LIGHTMAP_H

#include <math.h>

// encoder tables (no hardware sqrt on Gekko): code5[c] = 5-bit red/blue code
// already shifted for red (<< 11), code6[c] = green << 5, codeb[c] = blue
typedef struct
{
	uint16_t r[256], g[256], b[256];
} gc_lm_coder_t;

static inline void GC_LM_InitCoder( gc_lm_coder_t *k )
{
	for( unsigned c = 0; c < 256; c++ )
	{
		const float s = sqrtf( c / 255.0f );
		k->r[c] = (uint16_t)((unsigned)( s * 31.0f + 0.5f ) << 11 );
		k->g[c] = (uint16_t)((unsigned)( s * 63.0f + 0.5f ) << 5 );
		k->b[c] = (uint16_t)((unsigned)( s * 31.0f + 0.5f ));
	}
}

static inline uint16_t GC_LM_Encode( const gc_lm_coder_t *k, unsigned r, unsigned g, unsigned b )
{
	return k->r[r] | k->g[g] | k->b[b];
}

// decoded channels, 0..255
static inline unsigned GC_LM_R( unsigned v )
{
	const unsigned c = v >> 11;
	return ( c * c * 255U + 480U ) / 961U;
}

static inline unsigned GC_LM_G( unsigned v )
{
	const unsigned c = ( v >> 5 ) & 63U;
	return ( c * c * 255U + 1984U ) / 3969U;
}

static inline unsigned GC_LM_B( unsigned v )
{
	const unsigned c = v & 31U;
	return ( c * c * 255U + 480U ) / 961U;
}

static inline unsigned GC_LM_Sum( unsigned v )
{
	return GC_LM_R( v ) + GC_LM_G( v ) + GC_LM_B( v );
}

#endif // GC_LIGHTMAP_H
