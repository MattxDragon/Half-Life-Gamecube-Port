/*
s_gamecube.c - Nintendo GameCube 16 MB ARAM sound pool and 32 kHz AI DMA output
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
#if XASH_GAMECUBE

#include "common.h"
#include "sound.h"
#include "platform_gamecube.h"

#include <gccore.h>
#include <ogc/aram.h>
#include <ogc/audio.h>
#include <ogc/cache.h>
#include <string.h>

//
// 16 MB ARAM Coalescing Block Allocator + 32-byte Aligned DMA Bounce Buffer
//
#define GC_ARAM_MAX_BLOCKS  3072
#define GC_ARAM_BOUNCE_SIZE 8192

typedef struct gc_aram_block_s
{
	u32      addr;
	u32      size;
	int16_t  prev;
	int16_t  next;
	uint8_t  used;
	uint8_t  allocated_slot;
} gc_aram_block_t;

static struct
{
	qboolean        inited;
	u32             base;
	u32             end;
	u32             total_bytes;
	u32             used_bytes;
	int16_t         head;
	gc_aram_block_t blocks[GC_ARAM_MAX_BLOCKS];
} gc_aram;

static uint8_t gc_aram_bounce[GC_ARAM_BOUNCE_SIZE] ATTRIBUTE_ALIGN( 32 );

static int GC_ARAM_AllocSlot( void )
{
	for( int i = 0; i < GC_ARAM_MAX_BLOCKS; i++ )
	{
		if( !gc_aram.blocks[i].allocated_slot )
		{
			memset( &gc_aram.blocks[i], 0, sizeof( gc_aram.blocks[i] ));
			gc_aram.blocks[i].allocated_slot = 1;
			gc_aram.blocks[i].prev = -1;
			gc_aram.blocks[i].next = -1;
			return i;
		}
	}
	return -1;
}

static void GC_ARAM_ReleaseSlot( int idx )
{
	if( idx >= 0 && idx < GC_ARAM_MAX_BLOCKS )
		gc_aram.blocks[idx].allocated_slot = 0;
}

static void GC_ARAM_Status_f( void )
{
	u32 total = 0, used = 0, free_b = 0, largest = 0;
	GC_ARAM_GetStats( &total, &used, &free_b, &largest );
	Con_Printf( "ARAM: total %u KB, used %u KB, free %u KB (largest block %u KB)\n",
		total >> 10, used >> 10, free_b >> 10, largest >> 10 );
}

void GC_ARAM_Init( void )
{
	int first;

	if( gc_aram.inited )
		return;

	AR_Init( NULL, 0 );

	gc_aram.base = ( AR_GetBaseAddress() + 31U ) & ~31U;
	gc_aram.end  = AR_GetSize() & ~31U;
	// the top of ARAM carries the changelevel warm-reload handoff (sys_gamecube.c):
	// keep it out of the allocator so a new boot can read it back before anything else
	if( gc_aram.end > 0x00E60000U )
		gc_aram.end = 0x00E60000U;
	if( gc_aram.end <= gc_aram.base )
		gc_aram.end = gc_aram.base;

	gc_aram.total_bytes = gc_aram.end - gc_aram.base;
	gc_aram.used_bytes  = 0;

	memset( gc_aram.blocks, 0, sizeof( gc_aram.blocks ));
	first = GC_ARAM_AllocSlot();
	gc_aram.head = (int16_t)first;
	gc_aram.blocks[first].addr = gc_aram.base;
	gc_aram.blocks[first].size = gc_aram.total_bytes;
	gc_aram.blocks[first].used = 0;
	gc_aram.inited = true;

	SYS_Report( "ARAM initialized: base=0x%08x total=%u KB\n",
		gc_aram.base, gc_aram.total_bytes >> 10 );
}

void GC_ARAM_Shutdown( void )
{
	while( AR_GetDMAStatus( ))
		;
	gc_aram.inited = false;
}

static u32 GC_ARAM_Alloc_Impl( u32 size_bytes );
u32 GC_ARAM_Alloc( u32 size_bytes )
{
	extern qboolean GC_DVDCache_Shrink( void );
	extern void GC_DVDCache_Regrow( void );
	u32 addr = GC_ARAM_Alloc_Impl( size_bytes );

	// ARAM full (sounds): the disc cache gives back half its size rather than
	// letting the caller fall back to MEM1
	if( !addr && GC_DVDCache_Shrink( ))
	{
		addr = GC_ARAM_Alloc_Impl( size_bytes );
		GC_DVDCache_Regrow();
	}
	return addr;
}

static u32 GC_ARAM_Alloc_Impl( u32 size_bytes )
{
	u32 need;

	if( !gc_aram.inited )
		GC_ARAM_Init();

	if( size_bytes == 0 )
		size_bytes = 32;

	need = ( size_bytes + 31U ) & ~31U;

	for( int idx = gc_aram.head; idx >= 0; idx = gc_aram.blocks[idx].next )
	{
		gc_aram_block_t *blk = &gc_aram.blocks[idx];

		if( blk->used || blk->size < need )
			continue;

		if( blk->size - need >= 32U )
		{
			int rest = GC_ARAM_AllocSlot();
			if( rest >= 0 )
			{
				gc_aram_block_t *rblk = &gc_aram.blocks[rest];
				rblk->addr = blk->addr + need;
				rblk->size = blk->size - need;
				rblk->used = 0;
				rblk->prev = (int16_t)idx;
				rblk->next = blk->next;

				if( blk->next >= 0 )
					gc_aram.blocks[blk->next].prev = (int16_t)rest;

				blk->next = (int16_t)rest;
				blk->size = need;
			}
		}

		blk->used = 1;
		gc_aram.used_bytes += blk->size;
		return blk->addr;
	}

	return 0;
}

void GC_ARAM_Free( u32 aram_addr )
{
	if( !gc_aram.inited || !aram_addr )
		return;

	for( int idx = gc_aram.head; idx >= 0; idx = gc_aram.blocks[idx].next )
	{
		gc_aram_block_t *blk = &gc_aram.blocks[idx];

		if( blk->addr != aram_addr || !blk->used )
			continue;

		blk->used = 0;
		gc_aram.used_bytes -= blk->size;

		// Coalesce with next free block
		while( blk->next >= 0 && !gc_aram.blocks[blk->next].used )
		{
			int nxt = blk->next;
			gc_aram_block_t *nblk = &gc_aram.blocks[nxt];

			blk->size += nblk->size;
			blk->next = nblk->next;
			if( nblk->next >= 0 )
				gc_aram.blocks[nblk->next].prev = (int16_t)idx;

			GC_ARAM_ReleaseSlot( nxt );
		}

		// Coalesce with previous free block
		if( blk->prev >= 0 && !gc_aram.blocks[blk->prev].used )
		{
			int prev = blk->prev;
			gc_aram_block_t *pblk = &gc_aram.blocks[prev];

			pblk->size += blk->size;
			pblk->next = blk->next;
			if( blk->next >= 0 )
				gc_aram.blocks[blk->next].prev = (int16_t)prev;

			GC_ARAM_ReleaseSlot( idx );
		}

		return;
	}
}

qboolean GC_ARAM_Write( u32 aram_addr, const void *src, u32 len )
{
	const uint8_t *p = (const uint8_t *)src;

	if( !gc_aram.inited || !aram_addr || ( aram_addr & 31U ))
		return false;

	if( len == 0 )
		return true;

	while( len > 0 )
	{
		u32 chunk = ( len > GC_ARAM_BOUNCE_SIZE ) ? GC_ARAM_BOUNCE_SIZE : len;
		u32 aligned = ( chunk + 31U ) & ~31U;

		while( AR_GetDMAStatus( ))
			;

		memcpy( gc_aram_bounce, p, chunk );
		if( aligned > chunk )
			memset( gc_aram_bounce + chunk, 0, aligned - chunk );

		DCFlushRange( gc_aram_bounce, aligned );
		AR_StartDMAWrite( (u32)gc_aram_bounce, aram_addr, aligned );
		while( AR_GetDMAStatus( ))
			;

		p += chunk;
		aram_addr += chunk;
		len -= chunk;
	}

	return true;
}

qboolean GC_ARAM_Read( void *dst, u32 aram_addr, u32 len )
{
	uint8_t *out = (uint8_t *)dst;

	if( !gc_aram.inited || !aram_addr || !out )
		return false;

	while( len > 0 )
	{
		u32 offset_in_32 = aram_addr & 31U;
		u32 aram_aligned = aram_addr & ~31U;
		u32 max_payload  = GC_ARAM_BOUNCE_SIZE - 32U;
		u32 chunk        = ( len > max_payload ) ? max_payload : len;
		u32 xfer_len     = ( offset_in_32 + chunk + 31U ) & ~31U;

		while( AR_GetDMAStatus( ))
			;

		DCInvalidateRange( gc_aram_bounce, xfer_len );
		AR_StartDMARead( (u32)gc_aram_bounce, aram_aligned, xfer_len );
		while( AR_GetDMAStatus( ))
			;
		__asm__ volatile( "sync" ::: "memory" );

		memcpy( out, gc_aram_bounce + offset_in_32, chunk );

		out += chunk;
		aram_addr += chunk;
		len -= chunk;
	}

	return true;
}

void GC_ARAM_GetStats( u32 *total, u32 *used, u32 *free_bytes, u32 *largest_free )
{
	u32 largest = 0;

	if( total )
		*total = gc_aram.total_bytes;
	if( used )
		*used = gc_aram.used_bytes;
	if( free_bytes )
		*free_bytes = ( gc_aram.total_bytes >= gc_aram.used_bytes ) ? ( gc_aram.total_bytes - gc_aram.used_bytes ) : 0;

	for( int idx = gc_aram.head; idx >= 0; idx = gc_aram.blocks[idx].next )
	{
		if( !gc_aram.blocks[idx].used && gc_aram.blocks[idx].size > largest )
			largest = gc_aram.blocks[idx].size;
	}

	if( largest_free )
		*largest_free = largest;
}

//
// 32 kHz Stereo 16-bit Double-Buffered AI DMA Audio Output
//
#if XASH_SOUND == SOUND_GAMECUBE

#define GC_AI_DMA_SAMPLES 1024 // mono 16-bit samples = 512 stereo frames
#define GC_AI_DMA_BYTES   ( GC_AI_DMA_SAMPLES * (u32)sizeof( int16_t )) // 2048 bytes (16 ms @ 32 kHz)

static int16_t gc_ai_buf[2][GC_AI_DMA_SAMPLES] ATTRIBUTE_ALIGN( 32 );
static volatile u32 gc_ai_buf_idx = 0;
static volatile u32 gc_dma_read_pos = 0;
static volatile qboolean gc_audio_active = false;
static qboolean gc_audio_cmd_added = false;

static void GC_AudioDMACallback( void )
{
	u32 buf_idx;
	int16_t *dst;

	gc_ai_buf_idx ^= 1U;
	buf_idx = gc_ai_buf_idx;
	dst = gc_ai_buf[buf_idx];

	if( gc_audio_active && snd.initialized && snd.buffer && snd.samples > 0 )
	{
		u32 pos = gc_dma_read_pos;
		u32 total = (u32)snd.samples;
		const int16_t *src = (const int16_t *)snd.buffer;
		u32 first = GC_AI_DMA_SAMPLES;

		if( pos + first > total )
			first = total - pos;

		memcpy( dst, src + pos, first * sizeof( int16_t ));
		if( first < GC_AI_DMA_SAMPLES )
			memcpy( dst + first, src, ( GC_AI_DMA_SAMPLES - first ) * sizeof( int16_t ));

		pos = ( pos + GC_AI_DMA_SAMPLES ) % total;
		gc_dma_read_pos = pos;
		snd.samplepos = (int)pos;
	}
	else
	{
		memset( dst, 0, GC_AI_DMA_BYTES );
	}

	DCFlushRange( dst, GC_AI_DMA_BYTES );
	AUDIO_InitDMA( (u32)dst, GC_AI_DMA_BYTES );
}

qboolean SNDDMA_Init( void )
{
	int samplecount;

	GC_ARAM_Init();

	if( !gc_audio_cmd_added )
	{
		gc_audio_cmd_added = true;
		Cmd_AddCommand( "gc_aram", GC_ARAM_Status_f, "display GameCube ARAM sound pool usage" );
	}

	AUDIO_Init( NULL );
	AUDIO_SetDSPSampleRate( AI_SAMPLERATE_32KHZ );

	snd.format.speed    = SOUND_DMA_SPEED; // 32000 Hz
	snd.format.channels = 2;
	snd.format.width    = 2;

	samplecount = (int)s_samplecount.value;
	if( samplecount < 2048 || ( samplecount & ( samplecount - 1 )))
		samplecount = 4096; // 4096 stereo frames = 8192 mono samples = 128 ms @ 32 kHz

	snd.samples      = samplecount * snd.format.channels;
	snd.buffer       = Mem_Calloc( sndpool, (size_t)snd.samples * sizeof( int16_t ));
	snd.samplepos    = 0;
	gc_dma_read_pos  = 0;
	gc_ai_buf_idx    = 0;
	gc_audio_active  = true;

	memset( gc_ai_buf, 0, sizeof( gc_ai_buf ));
	DCFlushRange( gc_ai_buf[0], GC_AI_DMA_BYTES );
	DCFlushRange( gc_ai_buf[1], GC_AI_DMA_BYTES );

	AUDIO_RegisterDMACallback( GC_AudioDMACallback );
	AUDIO_InitDMA( (u32)gc_ai_buf[0], GC_AI_DMA_BYTES );
	AUDIO_StartDMA();

	snd.initialized  = true;
	snd.backend_name = "GameCube AI + ARAM";

	Con_Printf( "Using GameCube AI DMA: %d Hz stereo 16-bit (16 MB ARAM cache)\n", snd.format.speed );
	return true;
}

void SNDDMA_BeginPainting( void )
{
}

void SNDDMA_Submit( void )
{
}

void SNDDMA_Shutdown( void )
{
	Con_Printf( "Shutting down GameCube audio.\n" );

	gc_audio_active = false;
	snd.initialized = false;

	AUDIO_StopDMA();
	AUDIO_RegisterDMACallback( NULL );

	if( snd.buffer )
	{
		Mem_Free( snd.buffer );
		snd.buffer = NULL;
	}
}

void SNDDMA_Activate( qboolean active )
{
	gc_audio_active = active;
}

qboolean VoiceCapture_Init( void )
{
	return false;
}

void VoiceCapture_Shutdown( void )
{
}

qboolean VoiceCapture_Activate( qboolean activate )
{
	(void)activate;
	return false;
}

qboolean VoiceCapture_Lock( qboolean lock )
{
	(void)lock;
	return false;
}

#endif // XASH_SOUND == SOUND_GAMECUBE
#endif // XASH_GAMECUBE
