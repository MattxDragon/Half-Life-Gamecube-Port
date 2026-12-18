/*
s_load.c - sounds managment
Copyright (C) 2007 Uncle Mike

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.
*/

#include "common.h"
#include "client.h"
#include "sound.h"

// during registration it is possible to have more sounds
// than could actually be referenced during gameplay,
// because we don't want to free anything until we are
// sure we won't need it.
#if XASH_LOW_MEMORY
#if XASH_GAMECUBE // precache limit is 512 sounds
#define MAX_SFX      1024
#else
#define MAX_SFX      2048
#endif
#else
#define MAX_SFX      8192
#endif
#define MAX_SFX_HASH (MAX_SFX/4)

static int      s_numSfx = 0;
static sfx_t    s_knownSfx[MAX_SFX];
static sfx_t    *s_sfxHashList[MAX_SFX_HASH];
static qboolean s_registering = false;

#define SENTENCE_INDEX -99999 // unique sentence index
static string   s_sentenceImmediateName;	// keep dummy sentence name

/*
=================
S_SoundList_f
=================
*/
void S_SoundList_f( void )
{
	sfx_t	*sfx;
	int	i, totalSfx = 0;
	int	totalSize = 0;

	for( i = 0, sfx = s_knownSfx; i < s_numSfx; i++, sfx++ )
	{
		if( !sfx->name[0] )
			continue;

		wavdata_t *sc = sfx->cache;
		if( sc )
		{
			totalSize += sc->size;

			if( FBitSet( sc->flags, SOUND_LOOPED ))
				Con_Printf( "L" );
			else
				Con_Printf( " " );

			if( sfx->name[0] == '*' || !Q_strncmp( sfx->name, DEFAULT_SOUNDPATH, sizeof( DEFAULT_SOUNDPATH ) - 1 ))
				Con_Printf( " (%2db) %s : %s\n", sc->width * 8, Q_memprint( sc->size ), sfx->name );
			else Con_Printf( " (%2db) %s : " DEFAULT_SOUNDPATH "%s\n", sc->width * 8, Q_memprint( sc->size ), sfx->name );
			totalSfx++;
		}
	}

	Con_Printf( "-------------------------------------------\n" );
	Con_Printf( "%i total sounds\n", totalSfx );
	Con_Printf( "%s total memory\n", Q_memprint( totalSize ));
	Con_Printf( "\n" );
}

/*
=================
S_CreateDefaultSound
=================
*/
static wavdata_t *S_CreateDefaultSound( void )
{
	uint samples = SOUND_DMA_SPEED;
	uint channels = 1;
	uint width = 2;
	size_t size = samples * width * channels;

	wavdata_t *sc = Mem_Calloc( sndpool, sizeof( wavdata_t ) + size );

	sc->width = width;
	sc->channels = channels;
	sc->rate = SOUND_DMA_SPEED;
	sc->samples = samples;
	sc->size = size;

	return sc;
}

#if XASH_GAMECUBE
/*
=================
S_GC_StreamWAVToARAM

Large plain-PCM WAVs (the tram voice lines are 750-850 KB) are copied to ARAM
in 32 KB pieces instead of being read whole into MEM1 and then converted into a
second buffer: at the c0a0 -> c0a0a changelevel the heap had 3.5 MB free but no
contiguous 823 KB block (and the stock loader needs the file plus its PCM copy),
so the level load died with "out of memory". Only 8/16-bit PCM, 11/22/44 kHz,
mono/stereo, no cue/loop chunk qualifies; anything else returns NULL and takes
the normal path.
=================
*/
static wavdata_t *S_GC_StreamWAVToARAM( const char *name )
{
	extern uint32_t GC_ARAM_Alloc( uint32_t size_bytes );
	extern void GC_ARAM_Free( uint32_t aram_addr );
	extern qboolean GC_ARAM_Write( uint32_t aram_addr, const void *src, uint32_t len );
	enum { CHUNK = 32 * 1024 };
	string path;
	byte hdr[16];
	file_t *f;
	fs_offset_t filesize, pos = 12, data_pos = 0;
	uint32_t data_size = 0, fmt_rate = 0, fmt_tag = 0, fmt_ch = 0, fmt_bits = 0;
	qboolean have_fmt = false, bad = false;
	wavdata_t *w = NULL;

	if( Q_stricmp( COM_FileExtension( name ), "wav" ))
		return NULL;

	Q_snprintf( path, sizeof( path ), "sound/%s", name );
	filesize = FS_FileSize( path, false );
	if( filesize < 256 * 1024 )
		return NULL;

	f = FS_Open( path, "rb", false );
	if( !f )
		return NULL;

	if( FS_Read( f, hdr, 12 ) != 12 || memcmp( hdr, "RIFF", 4 ) || memcmp( hdr + 8, "WAVE", 4 ))
		goto fail;

	// walk the chunk list; seeking over 'data' is cheap
	while( pos + 8 <= filesize )
	{
		uint32_t csize;

		if( FS_Seek( f, pos, SEEK_SET ) < 0 || FS_Read( f, hdr, 8 ) != 8 )
			goto fail;

		csize = (uint32_t)hdr[4] | ( (uint32_t)hdr[5] << 8 ) | ( (uint32_t)hdr[6] << 16 ) | ( (uint32_t)hdr[7] << 24 );

		if( !memcmp( hdr, "fmt ", 4 ) && csize >= 16 )
		{
			if( FS_Read( f, hdr, 16 ) != 16 )
				goto fail;
			fmt_tag  = hdr[0] | ( hdr[1] << 8 );
			fmt_ch   = hdr[2] | ( hdr[3] << 8 );
			fmt_rate = (uint32_t)hdr[4] | ( (uint32_t)hdr[5] << 8 ) | ( (uint32_t)hdr[6] << 16 ) | ( (uint32_t)hdr[7] << 24 );
			fmt_bits = hdr[14] | ( hdr[15] << 8 );
			have_fmt = true;
		}
		else if( !memcmp( hdr, "data", 4 ))
		{
			data_pos = pos + 8;
			data_size = csize;
		}
		else if( !memcmp( hdr, "cue ", 4 ) || !memcmp( hdr, "smpl", 4 ))
			bad = true; // loop points: let the stock loader parse them

		pos += 8 + (fs_offset_t)csize + ( csize & 1 );
	}

	if( bad || !have_fmt || !data_pos || fmt_tag != 1 || ( fmt_bits != 16 && fmt_bits != 8 ) || ( fmt_ch != 1 && fmt_ch != 2 ))
		goto fail;
	if( fmt_rate != 11025 && fmt_rate != 22050 && fmt_rate != 44100 )
		goto fail;
	if( data_pos + data_size > filesize )
		data_size = (uint32_t)( filesize - data_pos ); // truncated file
	data_size -= data_size % (( fmt_bits / 8 ) * fmt_ch );
	if( data_size == 0 )
		goto fail;

	{
		uint32_t aram = GC_ARAM_Alloc( data_size );
		byte *buf = aram ? Mem_Malloc( sndpool, CHUNK ) : NULL;
		uint32_t done = 0;

		if( !aram || !buf )
		{
			if( aram ) GC_ARAM_Free( aram );
			goto fail;
		}

		if( FS_Seek( f, data_pos, SEEK_SET ) < 0 )
			done = data_size + 1; // force failure below

		while( done < data_size )
		{
			uint32_t n = Q_min( (uint32_t)CHUNK, data_size - done );

			if( FS_Read( f, buf, n ) != (fs_offset_t)n )
				break;

			// same conversions Sound_LoadWAV does for in-memory sounds
			if( fmt_bits == 16 )
			{
				// little endian -> native
				for( uint32_t i = 0; i + 1 < n; i += 2 )
				{
					byte t = buf[i];
					buf[i] = buf[i + 1];
					buf[i + 1] = t;
				}
			}
			else
			{
				// unsigned 8-bit -> signed
				for( uint32_t i = 0; i < n; i++ )
					buf[i] ^= 0x80;
			}

			if( !GC_ARAM_Write( aram + done, buf, n ))
				break;
			done += n;
		}

		Mem_Free( buf );

		if( done != data_size )
		{
			GC_ARAM_Free( aram );
			goto fail;
		}

		w = Mem_Calloc( sndpool, sizeof( wavdata_t ));
		w->size = data_size;
		w->loop_start = 0;
		w->samples = data_size / (( fmt_bits / 8 ) * fmt_ch );
		w->type = WF_PCMDATA;
		w->flags = SOUND_ARAM;
		w->rate = (word)fmt_rate;
		w->width = (byte)( fmt_bits / 8 );
		w->channels = (byte)fmt_ch;
		w->aram_addr = aram;
	}

	FS_Close( f );
	return w;

fail:
	FS_Close( f );
	return NULL;
}
#endif

/*
=================
S_LoadSound
=================
*/
static wavdata_t *S_LoadSound_Impl( sfx_t *sfx );
wavdata_t *S_LoadSound( sfx_t *sfx )
{
#if XASH_GAMECUBE
	if( sfx && !sfx->cache )
	{
		extern void GC_DVD_GetIOStats( double *secs, unsigned *calls );
		double io0, io1;
		unsigned c0, c1;
		GC_DVD_GetIOStats( &io0, &c0 );
		const double t0 = Platform_DoubleTime();
		wavdata_t *sc = S_LoadSound_Impl( sfx );
		const double dt = Platform_DoubleTime() - t0;
		GC_DVD_GetIOStats( &io1, &c1 );
		if( dt > 0.02 && Sys_CheckParm( "-gc_timelog" )) // load profiling only
			Con_Printf( "[GC-LOAD] sound %s %.3f s (io %.3f s in %u reads)\n", sfx->name, dt, io1 - io0, c1 - c0 );
		return sc;
	}
#endif
	return S_LoadSound_Impl( sfx );
}

static wavdata_t *S_LoadSound_Impl( sfx_t *sfx )
{
	wavdata_t	*sc = NULL;

	if( !sfx ) return NULL;

	// see if still in memory
	if( sfx->cache )
		return sfx->cache;

	if( COM_StringEmptyOrNULL( sfx->name ))
		return NULL;

	// load it from disk
	if( Q_stricmp( sfx->name, "*default" ))
	{
		// load it from disk
		if( s_warn_late_precache.value > 0 && cls.state == ca_active )
			Con_Printf( S_WARN "%s: late precache of %s\n", __func__, sfx->name );

#if XASH_GAMECUBE
		sc = S_GC_StreamWAVToARAM( sfx->name[0] == '*' ? sfx->name + 1 : sfx->name );
		if( !sc )
#endif
		if( sfx->name[0] == '*' )
			sc = FS_LoadSound( sfx->name + 1, NULL, 0 );
		else
			sc = FS_LoadSound( sfx->name, NULL, 0 );
	}

	if( !sc ) sc = S_CreateDefaultSound();

	if( sc->rate < SOUND_11k ) // some bad sounds
		Sound_Process( &sc, SOUND_11k, sc->width, sc->channels, SOUND_RESAMPLE );
	else if( sc->rate > SOUND_11k && sc->rate < SOUND_22k ) // some bad sounds
		Sound_Process( &sc, SOUND_22k, sc->width, sc->channels, SOUND_RESAMPLE );
	else if( sc->rate > SOUND_22k && sc->rate != SOUND_DMA_SPEED ) // some bad sounds
		Sound_Process( &sc, SOUND_DMA_SPEED, sc->width, sc->channels, SOUND_RESAMPLE );

#if XASH_GAMECUBE
	if( sc && sc->size > 0 && !FBitSet( sc->flags, SOUND_ARAM ))
	{
		extern uint32_t GC_ARAM_Alloc( uint32_t size_bytes );
		extern void GC_ARAM_Free( uint32_t aram_addr );
		extern qboolean GC_ARAM_Write( uint32_t aram_addr, const void *src, uint32_t len );

		uint32_t aram_addr = GC_ARAM_Alloc((uint32_t)sc->size );
		if( aram_addr && GC_ARAM_Write( aram_addr, sc->buffer, (uint32_t)sc->size ))
		{
			wavdata_t *hdr = Mem_Calloc( sndpool, sizeof( wavdata_t ));
			memcpy( hdr, sc, sizeof( wavdata_t ));
			hdr->aram_addr = aram_addr;
			SetBits( hdr->flags, SOUND_ARAM );
			FS_FreeSound( sc );
			sc = hdr;
		}
		else if( aram_addr )
		{
			GC_ARAM_Free( aram_addr );
		}
	}
#endif

	sfx->cache = sc;

	return sfx->cache;
}

/*
==================
S_FindName

==================
*/
sfx_t *S_FindName( const char *pname, qboolean *pfInCache )
{
	sfx_t	*sfx;
	uint	i;
	string	name;

	if( COM_StringEmptyOrNULL( pname ) || !snd.initialized )
		return NULL;

	if( Q_strlen( pname ) >= sizeof( sfx->name ))
		return NULL;

	Q_strncpy( name, pname, sizeof( name ));
	COM_FixSlashes( name );

	// see if already loaded
	uint hash = COM_HashKey( name, MAX_SFX_HASH );
	for( sfx = s_sfxHashList[hash]; sfx; sfx = sfx->hashNext )
	{
		if( !Q_strcmp( sfx->name, name ))
		{
			if( pfInCache )
			{
				// indicate whether or not sound is currently in the cache.
				*pfInCache = ( sfx->cache != NULL ) ? true : false;
			}
			// prolonge registration
			sfx->servercount = cl.servercount;
			return sfx;
		}
	}

	// find a free sfx slot spot
	for( i = 0, sfx = s_knownSfx; i < s_numSfx; i++, sfx++)
		if( !sfx->name[0] ) break; // free spot

	if( i == s_numSfx )
	{
		if( s_numSfx == MAX_SFX )
			return NULL;
		s_numSfx++;
	}

	sfx = &s_knownSfx[i];
	memset( sfx, 0, sizeof( *sfx ));
	if( pfInCache ) *pfInCache = false;
	Q_strncpy( sfx->name, name, sizeof( sfx->name ));
	sfx->servercount = cl.servercount;
	sfx->hashValue = COM_HashKey( sfx->name, MAX_SFX_HASH );

	// link it in
	sfx->hashNext = s_sfxHashList[sfx->hashValue];
	s_sfxHashList[sfx->hashValue] = sfx;

	return sfx;
}

/*
==================
S_FreeSound
==================
*/
void S_FreeSound( sfx_t *sfx )
{
	if( !sfx || !sfx->name[0] )
		return;

	// de-link it from the hash tree
	sfx_t **prev = &s_sfxHashList[sfx->hashValue];
	while( 1 )
	{
		sfx_t *hashSfx = *prev;
		if( !hashSfx )
			break;

		if( hashSfx == sfx )
		{
			*prev = hashSfx->hashNext;
			break;
		}
		prev = &hashSfx->hashNext;
	}

	if( clgame.soundFuncs.pfnS_FreeSound )
	{
		clgame.soundFuncs.pfnS_FreeSound( sfx, sfx - s_knownSfx );
		return;
	}

	if( sfx->cache )
		FS_FreeSound( sfx->cache );
	memset( sfx, 0, sizeof( *sfx ));
}

/*
=====================
S_BeginRegistration

=====================
*/
void S_BeginRegistration( void )
{
	snd.have_ambient_sfx = false;

	// check for automatic ambient sounds
	for( int i = 0; i < NUM_AMBIENTS; i++ )
	{
		if( !GI->ambientsound[i][0] )
			continue;	// empty slot

		snd.ambient_sfx[i] = S_RegisterSound( GI->ambientsound[i] );
		if( snd.ambient_sfx[i] )
			snd.have_ambient_sfx = true; // allow auto-ambients
	}

	s_registering = true;
}

/*
=====================
S_EndRegistration

=====================
*/
void S_EndRegistration( void )
{
	sfx_t	*sfx;
	int	i;

	if( !s_registering || !snd.initialized )
		return;

	// free any sounds not from this registration sequence
	for( i = 0, sfx = s_knownSfx; i < s_numSfx; i++, sfx++ )
	{
		if( !sfx->name[0] || !Q_stricmp( sfx->name, "*default" ))
			continue; // don't release default sound

		if( sfx->servercount != cl.servercount )
			S_FreeSound( sfx ); // don't need this sound
	}

	// load everything in
	for( i = 0, sfx = s_knownSfx; i < s_numSfx; i++, sfx++ )
	{
		if( !sfx->name[0] )
			continue;
		S_LoadSound( sfx );
	}
	s_registering = false;
}

/*
==================
S_RegisterSound

==================
*/
sound_t S_RegisterSound( const char *name )
{
	sfx_t	*sfx;

	if( COM_StringEmptyOrNULL( name ) || !snd.initialized )
		return -1;

	if( S_TestSoundChar( name, '!' ))
	{
		Q_strncpy( s_sentenceImmediateName, name, sizeof( s_sentenceImmediateName ));
		return SENTENCE_INDEX;
	}

	// some stupid mappers used leading '/' or '\' in path to models or sounds
	if( name[0] == '/' || name[0] == '\\' ) name++;
	if( name[0] == '/' || name[0] == '\\' ) name++;

	sfx = S_FindName( name, NULL );
	if( !sfx ) return -1;

	sfx->servercount = cl.servercount;
	if( !s_registering ) S_LoadSound( sfx );

	return sfx - s_knownSfx;
}

sfx_t *S_GetSfxByHandle( sound_t handle )
{
	if( !snd.initialized )
		return NULL;

	// create new sfx
	if( handle == SENTENCE_INDEX )
		return S_FindName( s_sentenceImmediateName, NULL );

	if( handle < 0 || handle >= s_numSfx )
		return NULL;

	return &s_knownSfx[handle];
}

/*
=================
S_InitSounds
=================
*/
void S_InitSounds( void )
{
	// create unused 0-entry
	Q_strncpy( s_knownSfx->name, "*default", sizeof( s_knownSfx->name ));
	s_knownSfx->hashValue = COM_HashKey( s_knownSfx->name, MAX_SFX_HASH );
	s_knownSfx->hashNext = s_sfxHashList[s_knownSfx->hashValue];
	s_sfxHashList[s_knownSfx->hashValue] = s_knownSfx;
	s_knownSfx->cache = S_CreateDefaultSound();
	s_numSfx = 1;
}

/*
=================
S_FreeSounds
=================
*/
void S_FreeSounds( void )
{
	sfx_t	*sfx;
	int	i;

	if( !snd.initialized )
		return;

	// stop all sounds
	S_StopAllSounds( true );

	// free all sounds
	for( i = 0, sfx = s_knownSfx; i < s_numSfx; i++, sfx++ )
		S_FreeSound( sfx );


	memset( s_knownSfx, 0, sizeof( s_knownSfx ));
	memset( s_sfxHashList, 0, sizeof( s_sfxHashList ));

	s_numSfx = 0;
}
