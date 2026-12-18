/*
sys_gamecube.c - Nintendo GameCube system, storage and timer backend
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

#include <gccore.h>
#include <fat.h>
#include <ogc/disc_io.h>
#include <ogc/dvd.h>
#include <ogc/lwp_watchdog.h>
#include <ogc/system.h>
#include <sys/stat.h>
#include <sys/iosupport.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <malloc.h>
#include "platform_gamecube.h"

static char gc_basedir[256] = "sd:/hl";
static char gc_writedir[256] = "sd:/hl";
static qboolean gc_readonly = false;
static qboolean gc_initialized = false;
static volatile qboolean gc_reset_requested = false;
static u64 gc_start_ticks = 0;
static qboolean gc_fat_inited = false;
static qboolean gc_dvd_tried = false;
static void GC_DVDMountOnce( void );
static void GC_HandoffConsume( void );
static char gc_handoff_img[128];
static u64  gc_logtime_base;

int GC_LogTimeMs( void )
{
	if( !gc_logtime_base )
		return -1;
	return (int)ticks_to_millisecs( gettime() - gc_logtime_base );
}
static u64  gc_reload_tick;

// this boot is a warm reload (changelevel), not a power-on
qboolean GC_IsWarmReload( void )
{
	return gc_reload_tick != 0;
}

// ms since main() of a boot that came from a warm reload (0 on a normal boot)
unsigned GC_MsSinceReload( void )
{
	if( !gc_reload_tick )
		return 0;
	return (unsigned)ticks_to_millisecs( gettime() - gc_reload_tick );
}
static char gc_handoff_args[192];
#include "gc_perf.h"
static double gcp_cur[GCP_NUM], gcp_sum[GCP_NUM], gcp_time, gcp_worst;
static unsigned gcp_frames, gcp_slow, gcp_load_ms;
static char gcp_map[32];

void GC_Perf_Add( int bucket, double secs )
{
	if( bucket >= 0 && bucket < GCP_NUM )
		gcp_cur[bucket] += secs;
}

// once per host frame; only frames in game (not paused, no menu) are counted
void GC_Perf_Frame( double secs, int counting, const char *map )
{
	if( counting && secs > 0.0 && secs < 1.0 )
	{
		for( int i = 0; i < GCP_NUM; i++ )
			gcp_sum[i] += gcp_cur[i];
		gcp_time += secs;
		gcp_frames++;
		if( secs > 1.0 / 30.0 + 0.002 )
			gcp_slow++;
		if( secs > gcp_worst )
			gcp_worst = secs;
		if( map && map[0] )
			Q_strncpy( gcp_map, map, sizeof( gcp_map ));
		if(( gcp_frames % 300 ) == 0 )
		{
			const double n = gcp_frames * 0.001;
			SYS_Report( "[GC-PERF] %s %u frames avg %.1f ms: server %.1f client %.1f screen %.1f world %.1f present %.1f vsync %.1f sound %.1f\n",
				gcp_map, gcp_frames, gcp_time / n, gcp_sum[GCP_SERVER] / n, gcp_sum[GCP_CLIENT] / n, gcp_sum[GCP_SCREEN] / n,
				gcp_sum[GCP_WORLD] / n, gcp_sum[GCP_PRESENT] / n, gcp_sum[GCP_VSYNC] / n, gcp_sum[GCP_SOUND] / n );
		}
	}
	memset( gcp_cur, 0, sizeof( gcp_cur ));
}

void GC_Perf_SetLoadMs( unsigned ms )
{
	gcp_load_ms = ms;
}

// one line per level, appended to <save folder>/gc_perf.txt when that is on SD
void GC_Perf_Write( void )
{
	char path[300];
	FILE *f;
	double n;

	if( gcp_frames < 30 || !Q_strncmp( gc_writedir, "ram:", 4 ) || !Q_strncmp( gc_writedir, "dvd:", 4 ))
		return;
	Q_snprintf( path, sizeof( path ), "%s/gc_perf.txt", gc_writedir );
	f = fopen( path, "a" );
	if( !f )
		return;
	n = gcp_frames * 0.001; // sums in s -> ms per frame
	fprintf( f, "%s: load %u ms | %u frames, avg %.1f ms (%.1f fps), worst %.0f ms, %u%% slower than 30 fps | ms/frame: server %.1f client %.1f (screen %.1f: world %.1f present %.1f vsync-wait %.1f) sound %.1f\n",
		gcp_map, gcp_load_ms, gcp_frames, gcp_time / n, gcp_frames / gcp_time, gcp_worst * 1000.0, gcp_slow * 100U / gcp_frames,
		gcp_sum[GCP_SERVER] / n, gcp_sum[GCP_CLIENT] / n, gcp_sum[GCP_SCREEN] / n, gcp_sum[GCP_WORLD] / n,
		gcp_sum[GCP_PRESENT] / n, gcp_sum[GCP_VSYNC] / n, gcp_sum[GCP_SOUND] / n );
	fclose( f );
	gcp_frames = 0;
}

static int  gc_reload_mode;
static qboolean gc_testchain;

static char gc_diag[640];
static void GC_Diag( const char *fmt, ... )
{
	size_t len = strlen( gc_diag );
	va_list ap;

	if( len >= sizeof( gc_diag ) - 2 )
		return;
	va_start( ap, fmt );
	vsnprintf( gc_diag + len, sizeof( gc_diag ) - len, fmt, ap );
	va_end( ap );
	SYS_Report( "[GC-DIAG] %s", gc_diag + len );
}

/*
Swiss keeps its resident disc-emulation code at the top of MEM1 when it boots an
.iso. SDK games honour the ArenaHi it leaves at 0x80000034; libogc ignores that and
takes everything up to 0x81800000 from the linker, so the heap, XFB and GX FIFO
would overwrite Swiss and crash on the first emulated disc read. Cap Arena1 at
0x81780000 (512 KB reserved), or lower if the loader asked for it. Runs as a
constructor, before main() and before the first malloc.
*/
#define GC_SWISS_ARENA_HI 0x81780000U
static u32 gc_arena_hi_orig, gc_arena_hi_lowmem, gc_arena_hi_cap;

__attribute__(( constructor( 101 )))
static void GC_ReserveLoaderMemory( void )
{
	u32 hi = (u32)(uintptr_t)SYS_GetArena1Hi();
	u32 lowmem = *(volatile u32 *)0x80000034; // OS ArenaHi set by IPL / loader
	u32 simmem = *(volatile u32 *)0x800000F0; // simulated memory size set by IPL / loader
	u32 cap = 0x81800000U;

	gc_arena_hi_orig = hi;
	gc_arena_hi_lowmem = lowmem;

	// 1) a loader that keeps code at the top of MEM1 says so in low memory: then use
	//    exactly what it leaves us
	if( lowmem >= 0x81600000U && lowmem < cap )
		cap = lowmem & ~31U;
	if( simmem >= 0x01600000U && simmem < 0x01800000U && 0x80000000U + simmem < cap )
		cap = ( 0x80000000U + simmem ) & ~31U;

	// 2) nothing announced but booted from hl_gc.iso (our disc ID in low memory, i.e.
	//    Swiss or a real disc): keep the fixed 512 KB in case something is resident.
	//    It costs the c0a0 -> c0a0a transition its last contiguous blocks (OOM in
	//    Dolphin with it forced on), so `-gc_noreserve` in xash_args.txt drops it.
	//    SD/DOL boots keep the full 24 MB.
	if( cap == 0x81800000U && !memcmp((const void *)0x80000000, "GHLX", 4 ))
		cap = GC_SWISS_ARENA_HI;

	gc_arena_hi_cap = cap;
	if( hi > cap && hi <= 0x81800000U ) // leave GC_BIGMEM test builds alone
		SYS_SetArena1Hi((void *)(uintptr_t)cap );
}

// `-gc_noreserve`: undo the fixed reserve (never what a loader announced). Safe at
// any time before the heap reaches the top, i.e. during startup.
static void GC_DropFixedReserve( void )
{
	u32 top = 0x81800000U;

	if( gc_arena_hi_cap != GC_SWISS_ARENA_HI || gc_arena_hi_orig > 0x81800000U )
		return;
	SYS_SetArena1Hi((void *)(uintptr_t)top );
	gc_arena_hi_cap = top;
}

static void GC_FatInitOnce( void )
{
	if( gc_fat_inited )
		return;
	gc_fat_inited = true;
	fatInitDefault();
}

/*
GameCube has no command line: Dolphin and most loaders pass no argv to a DOL.
Read optional extra arguments (e.g. "-dev 2 +map c1a0") from
<sd|fat>:/hl/xash_args.txt so test and debug launches need no rebuild.
*/
int GameCube_GetArgv( int argc, char **argv, char ***out_argv )
{
	static const char *const paths[] = { "sd:/hl/xash_args.txt", "fat:/hl/xash_args.txt", "dvd:/hl/xash_args.txt" };
	static char  buf[1024];
	static char *args[64];
	int count = 0, i;
	FILE *f = NULL;
	size_t len;
	char *p;

	*out_argv = argv;

	// route printf/stderr to OSReport (Dolphin log) before anything else prints
	SYS_STDIO_Report( true );
	GC_HandoffConsume(); // before anything uses ARAM
	GC_DVDMountOnce();
	GC_FatInitOnce();

	for( i = 0; i < (int)ARRAYSIZE( paths ) && !f; i++ )
		f = fopen( paths[i], "rb" );
	if( !f && !gc_handoff_args[0] )
		return argc;

	len = 0;
	if( f )
	{
		len = fread( buf, 1, sizeof( buf ) - 1 - sizeof( gc_handoff_args ) - 1, f );
		fclose( f );
	}
	buf[len] = '\0';

	// after a warm reload: keep the file's -options, replace its +commands
	if( gc_handoff_args[0] )
	{
		char *src = buf, *dst = buf;
		qboolean skip = false;

		while( *src )
		{
			char *tok;
			while( *src == ' ' || *src == '\t' || *src == '\r' || *src == '\n' )
				src++;
			if( !*src )
				break;
			tok = src;
			while( *src && *src != ' ' && *src != '\t' && *src != '\r' && *src != '\n' )
				src++;
			if( *tok == '+' )
				skip = true;
			else if( *tok == '-' )
				skip = false;
			if( !skip )
			{
				memmove( dst, tok, src - tok );
				dst += src - tok;
				*dst++ = ' ';
			}
		}
		*dst = '\0';
		Q_strncat( buf, gc_handoff_args, sizeof( buf ));
	}

	args[count++] = ( argc > 0 && argv && argv[0] ) ? argv[0] : (char *)"xash";
	for( i = 1; i < argc && count < (int)ARRAYSIZE( args ) - 1; i++ )
		args[count++] = argv[i];

	for( p = buf; *p && count < (int)ARRAYSIZE( args ) - 1; )
	{
		while( *p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' )
			*p++ = '\0';
		if( !*p )
			break;
		args[count++] = p;
		while( *p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n' )
			p++;
	}
	args[count] = NULL;

	for( i = 1; i < count; i++ )
	{
		if( !Q_stricmp( args[i], "-gc_noreserve" ))
			GC_DropFixedReserve();
		else if( !Q_stricmp( args[i], "-gc_noreload" ))
			gc_reload_mode = 0;
		else if( !Q_stricmp( args[i], "-gc_reloadonce" ))
			gc_reload_mode = 1;
		else if( !Q_stricmp( args[i], "-gc_testchain" ))
			gc_testchain = true;
		else if( !Q_stricmp( args[i], "-gc_logtime" ))
			gc_logtime_base = gettime();
	}

	*out_argv = args;
	return count;
}

static void GC_ResetCallback( u32 irq, void *ctx )
{
	(void)irq;
	(void)ctx;
	gc_reset_requested = true;
}

static qboolean GC_DevicePresent( const char *root )
{
	char devname[32];
	const char *colon;
	size_t len;

	if( !root || !root[0] )
		return false;

	colon = strchr( root, ':' );
	if( !colon )
		return true; // relative path / current working device

	len = (size_t)( colon - root ) + 1U; // include trailing ':' for FindDevice()
	if( len < 2 || len >= sizeof( devname ))
		return false;

	memcpy( devname, root, len );
	devname[len] = '\0';
	return FindDevice( devname ) >= 0;
}

static qboolean GC_FileOrDirExists( const char *path )
{
	struct stat st;
	return stat( path, &st ) == 0;
}

static qboolean GC_HasGameData( const char *root )
{
	char probe[300];

	if( !GC_DevicePresent( root ))
		return false;

	Q_snprintf( probe, sizeof( probe ), "%s/valve/halflife.wad", root );
	if( GC_FileOrDirExists( probe ))
		return true;

	// only the real game WAD counts: an empty valve/ folder (or one holding just
	// saves) must never shadow the game data on dvd:/
	return false;
}

static qboolean GC_IsDirWritable( const char *root )
{
	char testpath[320];
	int fd;

	if( !GC_DevicePresent( root ))
		return false;

	// DVD ISO9660 is always read-only
	if( !Q_strnicmp( root, "dvd:", 4 ))
		return false;

	// never create <root>/valve here: the first save/config write makes it lazily
	mkdir( root, 0777 );

	Q_snprintf( testpath, sizeof( testpath ), "%s/.gc_rw_test", root );
	fd = open( testpath, O_WRONLY | O_CREAT | O_TRUNC, 0666 );
	if( fd < 0 )
		return false;

	write( fd, "GC", 2 );
	close( fd );
	unlink( testpath );
	return true;
}

static void GC_DetectStorageRoots( void )
{
	static const char *const candidates[] = {
		"sd:/hl",
		"fat:/hl",
		"carda:/hl",
		"cardb:/hl",
		"gcsd2:/hl",
		"dvd:/hl",
		"sd:",
		"fat:",
		"carda:",
		"cardb:",
		"gcsd2:",
		"dvd:",
	};
	static const char *const rw_fallbacks[] = {
		"sd:/hl",
		"fat:/hl",
		"carda:/hl",
		"cardb:/hl",
		"gcsd2:/hl",
	};

	const char *found_base = NULL;

	for( size_t i = 0; i < ARRAYSIZE( candidates ); i++ )
	{
		if( GC_HasGameData( candidates[i] ))
		{
			found_base = candidates[i];
			break;
		}
	}

	// Relative fallback if FAT set app cwd
	if( !found_base )
	{
		if( GC_HasGameData( "hl" ))
			found_base = "hl";
		else if( GC_HasGameData( "." ))
			found_base = ".";
	}

	if( found_base )
		Q_strncpy( gc_basedir, found_base, sizeof( gc_basedir ));
	else
		Q_strncpy( gc_basedir, "sd:/hl", sizeof( gc_basedir ));

	if( GC_IsDirWritable( gc_basedir ))
	{
		Q_strncpy( gc_writedir, gc_basedir, sizeof( gc_writedir ));
		gc_readonly = false;
	}
	else
	{
		qboolean found_rw = false;

		// game data is read-only (dvd:/): saves and config.cfg go to <sd>/hl/save, so
		// the engine writes <sd>/hl/save/valve/{save/*.sav,config.cfg} and nothing
		// ever appears in <sd>/hl/valve to look like an install
		for( size_t i = 0; i < ARRAYSIZE( rw_fallbacks ); i++ )
		{
			if( GC_IsDirWritable( rw_fallbacks[i] ))
			{
				char sub[300];

				Q_snprintf( gc_writedir, sizeof( gc_writedir ), "%s/save", rw_fallbacks[i] );
				mkdir( gc_writedir, 0777 );
				Q_snprintf( sub, sizeof( sub ), "%s/valve", gc_writedir );
				mkdir( sub, 0777 );
				Q_snprintf( sub, sizeof( sub ), "%s/valve/save", gc_writedir );
				mkdir( sub, 0777 );
				found_rw = true;
				break;
			}
		}

		gc_readonly = !found_rw;
		if( gc_readonly )
		{
			GC_RamFS_Init();
			Q_strncpy( gc_writedir, "ram:/hl/save", sizeof( gc_writedir ));
			mkdir( "ram:/hl", 0777 );
			mkdir( "ram:/hl/save", 0777 );
			mkdir( "ram:/hl/save/valve", 0777 );
			mkdir( "ram:/hl/save/valve/save", 0777 );
		}
	}

	SYS_Report( "GameCube storage: base='%s' write='%s' readonly=%d\n",
		gc_basedir, gc_writedir, (int)gc_readonly );
	GC_Diag( "base %s write %s\n", gc_basedir, gc_writedir );
	GC_Diag( "mem top %08x (lowmem %08x)\n", (unsigned)(uintptr_t)SYS_GetArena1Hi(), (unsigned)gc_arena_hi_lowmem );
	SYS_Report( "GameCube Arena1Hi: linker 0x%08x, lowmem 0x%08x, now 0x%08x (bss end 0x%08x)\n",
		(unsigned)gc_arena_hi_orig, (unsigned)gc_arena_hi_lowmem,
		(unsigned)(uintptr_t)SYS_GetArena1Hi(), (unsigned)(uintptr_t)SYS_GetArena1Lo( ));
}

static volatile s32 gc_dvd_probe_res = -999;
static u8 gc_dvd_bounce[32 * 2048] ATTRIBUTE_ALIGN(32); // one GC_DVDC_BLOCK_BYTES block

static void GC_DVDProbeCB( s32 result, dvdcmdblk *block )
{
	(void)block;
	gc_dvd_probe_res = result;
}

/*
Every disc read goes through here. Swiss's disc emulation (and the real drive)
want a 32-byte aligned destination, a length that is a multiple of 32, a 4-byte
aligned disc offset and modest transfer sizes, so: at most 32 KB per DVD_ReadPrio,
offset rounded down to 4, length rounded up to 32, and a 32-byte aligned bounce
buffer unless the caller's buffer already meets all of that.
*/
#define GC_DVD_CHUNK 32768U
static bool GC_DVDReadSafe( void *dst, u32 len, u32 offset )
{
	static dvdcmdblk blk;
	u8 *out = (u8 *)dst;

	if( !dst || !len )
		return false;

	while( len > 0 )
	{
		u32 lead = offset & 3U;
		u32 hw_off = offset - lead;
		u32 slice = lead ? GC_DVD_CHUNK - 32U : GC_DVD_CHUNK; // keep hw_len <= 32 KB
		u32 hw_len;

		if( slice > len )
			slice = len;
		hw_len = ( lead + slice + 31U ) & ~31U;

		if( !lead && !((uintptr_t)out & 31U ) && !( slice & 31U ))
		{
			// caller buffer is already DMA-safe (this includes the cache's own
			// staging block, gc_dvd_bounce): read straight into it
			DCInvalidateRange( out, slice );
			if( DVD_ReadPrio( &blk, out, slice, (s64)hw_off, 2 ) < 0 )
				return false;
		}
		else
		{
			DCInvalidateRange( gc_dvd_bounce, hw_len );
			if( DVD_ReadPrio( &blk, gc_dvd_bounce, hw_len, (s64)hw_off, 2 ) < 0 )
				return false;
			memcpy( out, gc_dvd_bounce + lead, slice );
		}

		out += slice;
		offset += slice;
		len -= slice;
	}
	return true;
}

/*
When the DVD cannot be read (Swiss emulates the disc for Nintendo SDK games, but
libogc's DVD calls go to the real drive), read the same hl_gc.iso straight from
the SD card instead. The ISO9660 code and the ARAM sector cache sit on top of
this reader either way.
*/
static int gc_img_fd = -1;
static char gc_img_path[256];

static u32 gc_dvdc_hits_get( void );
static u32 gc_dvdc_misses_get( void );
static u32    gc_dvd_nreads, gc_dvd_nkb; // load profiling (-gc_timelog)
static double gc_dvd_secs;
static u32    gc_dvd_maxsec; // end of the most recent disc read (the load's last file)
static inline qboolean GC_DVDCache_IsHot( u32 block );

void GC_DVD_ReportStats( const char *tag )
{
	SYS_Report( "[GC-DVD] %s: %u disc reads, %u KB, %.2f s in reads; cache %u hits %u misses\n",
		tag, (unsigned)gc_dvd_nreads, (unsigned)gc_dvd_nkb, gc_dvd_secs, (unsigned)gc_dvdc_hits_get(), (unsigned)gc_dvdc_misses_get());
}

static bool GC_DVD_ReadDirect2( sec_t sector, sec_t numSectors, void *buffer );
static bool GC_DVD_ReadDirect( sec_t sector, sec_t numSectors, void *buffer )
{
	const double t0 = Platform_DoubleTime();
	const bool ok = GC_DVD_ReadDirect2( sector, numSectors, buffer );

	gc_dvd_secs += Platform_DoubleTime() - t0;
	if( ok && !GC_DVDCache_IsHot( (u32)sector / 32U )) // 32 = GC_DVDC_BLOCK_SECTORS
		gc_dvd_maxsec = (u32)( sector + numSectors ); // where the load left off (past the shared files)
	gc_dvd_nreads++;
	gc_dvd_nkb += (u32)numSectors * 2U;
	return ok;
}

static bool GC_DVD_ReadDirect2( sec_t sector, sec_t numSectors, void *buffer )
{
	if( !buffer || numSectors == 0 )
		return false;
	if( gc_img_fd >= 0 )
	{
		u8 *out = (u8 *)buffer;
		size_t want = (size_t)numSectors * 2048U;

		if( lseek( gc_img_fd, (off_t)sector * 2048, SEEK_SET ) < 0 )
			return false;
		while( want > 0 )
		{
			ssize_t n = read( gc_img_fd, out, want );
			if( n <= 0 )
				return false;
			out += n;
			want -= (size_t)n;
		}
		return true;
	}
	// the cache stages whole 64 KB blocks in gc_dvd_bounce itself: sector-aligned reads
	// into it go straight in (GC_DVDReadSafe's aligned path, 32 KB DMA slices), so
	// only refuse what would not fit
	if( buffer == gc_dvd_bounce && numSectors > sizeof( gc_dvd_bounce ) / 2048U )
		return false;
	return GC_DVDReadSafe( buffer, (u32)numSectors * 2048U, (u32)sector * 2048U );
}

/*
ARAM-backed DVD read cache.
The disc is read in small sector runs, so every path lookup would re-read the
directory extents from disc (two seeks per file probe during menu precache).
Keep the most recently used 32 KB disc blocks in ARAM instead: it costs no MEM1,
and an ARAM DMA is orders of magnitude faster than a DVD seek.
*/
// 64 KB blocks: every miss reads ahead to the end of its aligned 64 KB, so small
// sequential file reads (models, sprites, sounds) cost one seek per 64 KB
#define GC_DVDC_BLOCK_SECTORS 32U
#define GC_DVDC_BLOCK_BYTES   ( GC_DVDC_BLOCK_SECTORS * 2048U )
#define GC_DVDC_SLOTS         144 // 9 MB of ARAM: the shared models/sounds/sky stay cached across transitions
#define GC_DVDC_CORE_SLOTS    64  // what is left (4 MB) if sounds ever need the ARAM back

// warm reload: the blocks the previous boot cached (directories, shared models,
// sounds, WADs) are still in ARAM; the handoff carries their tags over
static u32 gc_dvdc_keep_aram = 0, gc_dvdc_keep_nslots = 0;
static u32 gc_dvdc_keep_tag[GC_DVDC_SLOTS];

// the "hot" disc range: files every map opens (weapon/player models, common
// sounds, sprites), laid out first by mk_gc_iso.py and recorded in the disc
// header. Their blocks are evicted last, so a level change finds them in ARAM.
static u32 gc_dvdc_hot_first = 0, gc_dvdc_hot_end = 0; // block range
static u32 gc_dvdc_nslots = GC_DVDC_SLOTS;

// warm reload: the DOL's .data, staged once in its own ARAM area (allocated just
// before the cache, so it lands at the same address in every boot) and reused by
// every later level change instead of being re-read from disc
#define GC_DATA_STAGE_BYTES ( 768U * 1024U )
static u32 gc_data_aram = 0, gc_data_valid = 0;
static u32 gc_data_keep_aram = 0, gc_data_keep_valid = 0;

static u32 gc_dvdc_aram = 0;
static qboolean gc_dvdc_disabled = false;
static u32 gc_dvdc_tag[GC_DVDC_SLOTS];   // block index + 1, 0 = empty
static u32 gc_dvdc_stamp[GC_DVDC_SLOTS];
// Blocks read while the engine boots (until a map starts spawning): WAD headers and
// directories, gfx/fonts, palette, sentences, client resources. Every warm reload
// reads them again, so they are never evicted (about 1.5 MB).
static u8 gc_dvdc_boot[GC_DVDC_SLOTS];
static qboolean gc_dvdc_bootphase = true;
void GC_DVDCache_EndBootPhase( void )
{
	gc_dvdc_bootphase = false;
}
static u32 gc_dvdc_clock = 0;
static u32 gc_dvdc_hits = 0, gc_dvdc_misses = 0;
static u32 gc_dvdc_hits_get( void ) { return gc_dvdc_hits; }
static u32 gc_dvdc_misses_get( void ) { return gc_dvdc_misses; }

// the shared files, plus the ISO directories just before them (every path lookup)
static inline qboolean GC_DVDCache_IsHot( u32 block )
{
	return gc_dvdc_hot_end && block + 8U >= gc_dvdc_hot_first && block < gc_dvdc_hot_end;
}

static inline u32 GC_DVDCache_SlotAddr( int slot )
{
	return gc_dvdc_aram + (u32)slot * GC_DVDC_BLOCK_BYTES;
}

static int GC_DVDCache_Lookup( u32 block )
{
	for( int i = 0; i < (int)gc_dvdc_nslots; i++ )
	{
		if( gc_dvdc_tag[i] == block + 1U )
			return i;
	}
	return -1;
}

// empty slot first, then the least recently used block outside the hot range;
// hot blocks are evicted (least recently used first) only once they would leave
// fewer than GC_DVDC_MIN_OTHER slots for everything else
#define GC_DVDC_MIN_OTHER 24
static int GC_DVDCache_Victim( void )
{
	int best = -1, best_hot = -1, nhot = 0;

	for( int i = 0; i < (int)gc_dvdc_nslots; i++ )
	{
		if( !gc_dvdc_tag[i] )
			return i;
		if( gc_dvdc_boot[i] )
			continue;
		if( GC_DVDCache_IsHot( gc_dvdc_tag[i] - 1U ))
		{
			nhot++;
			if( best_hot < 0 || gc_dvdc_stamp[i] < gc_dvdc_stamp[best_hot] )
				best_hot = i;
		}
		else if( best < 0 || gc_dvdc_stamp[i] < gc_dvdc_stamp[best] )
			best = i;
	}
	if( best < 0 || ( best_hot >= 0 && nhot > (int)gc_dvdc_nslots - GC_DVDC_MIN_OTHER ))
		best = best_hot;
	if( best < 0 ) // everything pinned (cannot happen with ~25 boot blocks): drop the pins
	{
		memset( gc_dvdc_boot, 0, sizeof( gc_dvdc_boot ));
		best = 0;
	}
	return best;
}

static void GC_DVDCache_ReadHotRange( void )
{
	// mk_gc_iso.py: 'HOT1', first sector, end sector at 0x3F0 of the disc header
	const u8 *h = gc_dvd_bounce + 0x3F0;

	if( !GC_DVD_ReadDirect( 0, 1, gc_dvd_bounce ) || memcmp( h, "HOT1", 4 ))
		return;
	gc_dvdc_hot_first = (( h[4] << 24 ) | ( h[5] << 16 ) | ( h[6] << 8 ) | h[7] ) / GC_DVDC_BLOCK_SECTORS;
	gc_dvdc_hot_end = ((( h[8] << 24 ) | ( h[9] << 16 ) | ( h[10] << 8 ) | h[11] ) + GC_DVDC_BLOCK_SECTORS - 1U ) / GC_DVDC_BLOCK_SECTORS;
	SYS_Report( "[GC] DVD read cache: shared files in blocks %u-%u (%u KB) are kept\n",
		(unsigned)gc_dvdc_hot_first, (unsigned)gc_dvdc_hot_end, (unsigned)( gc_dvdc_hot_end - gc_dvdc_hot_first ) * ( GC_DVDC_BLOCK_BYTES >> 10 ));
}

/*
ARAM safety valve: when an ARAM allocation (a sound) fails, the cache gives its
8 MB back and comes back at 4 MB in whatever is left, so sounds never fall
back to MEM1 because of it. Called from GC_ARAM_Alloc.
*/
qboolean GC_DVDCache_Shrink( void )
{
	if( !gc_dvdc_aram || gc_dvdc_nslots <= GC_DVDC_CORE_SLOTS )
		return false;
	GC_ARAM_Free( gc_dvdc_aram );
	gc_dvdc_aram = 0;
	gc_dvdc_nslots = GC_DVDC_CORE_SLOTS;
	memset( gc_dvdc_tag, 0, sizeof( gc_dvdc_tag ));
	return true;
}

void GC_DVDCache_Regrow( void )
{
	if( gc_dvdc_aram || gc_dvdc_disabled )
		return;
	gc_dvdc_aram = GC_ARAM_Alloc( gc_dvdc_nslots * GC_DVDC_BLOCK_BYTES );
	if( !gc_dvdc_aram )
		gc_dvdc_disabled = true;
	SYS_Report( "[GC] DVD read cache: ARAM is short, cache cut to %u KB\n", gc_dvdc_aram ? (unsigned)( gc_dvdc_nslots * GC_DVDC_BLOCK_BYTES ) >> 10 : 0U );
}

// every ISO read (cache hits included), for -gc_timelog load profiling
static double gc_io_secs;
static u32    gc_io_calls;
void GC_DVD_GetIOStats( double *secs, unsigned *calls )
{
	*secs = gc_io_secs;
	*calls = gc_io_calls;
}

static bool GC_DVD_ReadSectors_Impl( u32 sector, u32 numSectors, void *buffer );
static bool GC_DVD_ReadSectors( u32 sector, u32 numSectors, void *buffer )
{
	const double t0 = Platform_DoubleTime();
	const bool ok = GC_DVD_ReadSectors_Impl( sector, numSectors, buffer );
	gc_io_secs += Platform_DoubleTime() - t0;
	gc_io_calls++;
	return ok;
}

static bool GC_DVD_ReadSectors_Impl( u32 sector, u32 numSectors, void *buffer )
{
	u8 *dst = (u8 *)buffer;
	sec_t cur = sector;
	sec_t end = sector + numSectors;

	if( !buffer || numSectors == 0 )
		return false;

	if( !gc_dvdc_aram && !gc_dvdc_disabled )
	{
		gc_data_aram = GC_ARAM_Alloc( GC_DATA_STAGE_BYTES );
		if( gc_data_aram && gc_data_aram == gc_data_keep_aram )
			gc_data_valid = gc_data_keep_valid; // still holds the .data an earlier boot staged
		gc_dvdc_aram = GC_ARAM_Alloc( gc_dvdc_nslots * GC_DVDC_BLOCK_BYTES );
		GC_DVDCache_ReadHotRange();
		if( !gc_dvdc_aram )
			gc_dvdc_disabled = true;
		else if( gc_dvdc_keep_aram && gc_dvdc_keep_aram == gc_dvdc_aram && gc_dvdc_keep_nslots == gc_dvdc_nslots )
		{
			int kept = 0;
			memcpy( gc_dvdc_tag, gc_dvdc_keep_tag, sizeof( gc_dvdc_tag ));
			for( int i = 0; i < (int)gc_dvdc_nslots; i++ )
				kept += gc_dvdc_tag[i] ? 1 : 0;
			SYS_Report( "[GC] warm reload: kept %d cached disc blocks (%u KB) in ARAM\n", kept, (unsigned)kept * ( GC_DVDC_BLOCK_BYTES >> 10 ));
		}
		else
			SYS_Report( "[GC] DVD read cache: %u KB in ARAM\n", (unsigned)( gc_dvdc_nslots * GC_DVDC_BLOCK_BYTES ) >> 10 );
	}

	// big sequential reads (BSPs, WADs) bypass the cache so they don't evict the
	// directory and small-file blocks it exists for; big shared files (player.mdl)
	// are cached like the rest of the hot range
	if( gc_dvdc_disabled || !gc_dvdc_aram || ( numSectors >= 4 * GC_DVDC_BLOCK_SECTORS
		&& !( GC_DVDCache_IsHot( sector / GC_DVDC_BLOCK_SECTORS ) && GC_DVDCache_IsHot(( sector + numSectors - 1U ) / GC_DVDC_BLOCK_SECTORS ))))
		return GC_DVD_ReadDirect( sector, numSectors, buffer );

	while( cur < end )
	{
		u32 block = (u32)( cur / GC_DVDC_BLOCK_SECTORS );
		u32 first = (u32)( cur % GC_DVDC_BLOCK_SECTORS );
		u32 count = GC_DVDC_BLOCK_SECTORS - first;
		u32 slot_addr;
		int slot;

		if( count > (u32)( end - cur ))
			count = (u32)( end - cur );

		slot = GC_DVDCache_Lookup( block );
		if( slot < 0 )
		{
			// miss: fetch the whole aligned 32 KB block once and keep it in ARAM
			if( !GC_DVD_ReadDirect( (sec_t)block * GC_DVDC_BLOCK_SECTORS, GC_DVDC_BLOCK_SECTORS, gc_dvd_bounce ))
			{
				// e.g. last block runs past the end of the disc: read only what was asked
				if( !GC_DVD_ReadDirect( cur, count, dst ))
					return false;
				dst += count * 2048U;
				cur += count;
				continue;
			}

			slot = GC_DVDCache_Victim();
			gc_dvdc_tag[slot] = 0;
			if( GC_ARAM_Write( GC_DVDCache_SlotAddr( slot ), gc_dvd_bounce, GC_DVDC_BLOCK_BYTES ))
				gc_dvdc_tag[slot] = block + 1U;
			gc_dvdc_stamp[slot] = ++gc_dvdc_clock;
			gc_dvdc_boot[slot] = gc_dvdc_bootphase;
			gc_dvdc_misses++;
			{
				extern int Sys_CheckParm( const char *parm );
				if( Sys_CheckParm( "-gc_misslog" ))
					SYS_Report( "[GC-MISS] t=%.3f block %u hot %d slot %d\n", Platform_DoubleTime(), (unsigned)block, (int)GC_DVDCache_IsHot( block ), slot );
			}

			memcpy( dst, gc_dvd_bounce + first * 2048U, count * 2048U );
		}
		else
		{
			slot_addr = GC_DVDCache_SlotAddr( slot ) + first * 2048U;
			if( !GC_ARAM_Read( dst, slot_addr, count * 2048U ))
				return false;
			gc_dvdc_stamp[slot] = ++gc_dvdc_clock;
			if( gc_dvdc_bootphase )
				gc_dvdc_boot[slot] = 1;
			gc_dvdc_hits++;
		}

		dst += count * 2048U;
		cur += count;
	}

	return true;
}

/*
In-game read-ahead. The disc is laid out in file open order (mk_gc_iso.py
--order), so the files a map opens only after it has started (scripted
sentences, animation sequence groups, ride voice lines) sit right after the
last file its load read. Pull the next 256 KB into the ARAM cache once, on
the first in-game frame, so those late opens are ARAM copies instead of disc
seeks in the middle of play.
*/
#define GC_DVDC_PREFETCH_BLOCKS 4U // 256 KB: the load is held on screen meanwhile
void GC_DVD_PrefetchAhead( void )
{
	const double t0 = Platform_DoubleTime();
	u32 first, n = 0;

	if( gc_dvdc_disabled || !gc_dvdc_aram || !gc_dvd_maxsec || gc_img_fd >= 0 )
	{
		gc_dvd_maxsec = 0;
		return;
	}

	first = ( gc_dvd_maxsec + GC_DVDC_BLOCK_SECTORS - 1U ) / GC_DVDC_BLOCK_SECTORS;
	for( u32 block = first; block < first + GC_DVDC_PREFETCH_BLOCKS; block++ )
	{
		int slot;

		if( GC_DVDCache_Lookup( block ) >= 0 )
			continue;
		if( !GC_DVD_ReadDirect( (sec_t)block * GC_DVDC_BLOCK_SECTORS, GC_DVDC_BLOCK_SECTORS, gc_dvd_bounce ))
			break; // end of disc
		slot = GC_DVDCache_Victim();
		gc_dvdc_tag[slot] = 0;
		if( GC_ARAM_Write( GC_DVDCache_SlotAddr( slot ), gc_dvd_bounce, GC_DVDC_BLOCK_BYTES ))
			gc_dvdc_tag[slot] = block + 1U;
		gc_dvdc_stamp[slot] = ++gc_dvdc_clock;
		gc_dvdc_boot[slot] = 0;
		n++;
	}
	SYS_Report( "[GC-DVD] prefetched %u KB after sector %u in %.2f s (t=%.3f)\n", (unsigned)n * ( GC_DVDC_BLOCK_BYTES >> 10 ), (unsigned)gc_dvd_maxsec, Platform_DoubleTime() - t0, t0 );
	gc_dvd_maxsec = 0;
}

void GC_DVDCache_Stats( u32 *hits, u32 *misses )
{
	if( hits ) *hits = gc_dvdc_hits;
	if( misses ) *misses = gc_dvdc_misses;
}


static s32 GC_DVDWait( u32 timeout_ms )
{
	u64 t0 = gettime();

	while( gc_dvd_probe_res == -999 )
	{
		if( ticks_to_millisecs( diff_ticks( t0, gettime())) >= timeout_ms )
		{
			DVD_CancelAllAsync( NULL );
			return -1000; // timed out
		}
		usleep( 1000 );
	}
	return gc_dvd_probe_res;
}

static s32 GC_DVDReadPVD( dvdcmdblk *blk, u32 timeout_ms )
{
	// ISO9660 primary volume descriptor lives at sector 16
	DCInvalidateRange( gc_dvd_bounce, 2048 );
	gc_dvd_probe_res = -999;
	DVD_ReadAbsAsyncPrio( blk, gc_dvd_bounce, 2048, 16LL * 2048LL, GC_DVDProbeCB, 2 );
	return GC_DVDWait( timeout_ms );
}

static qboolean GC_TryMountDVD( void )
{
	static dvdcmdblk dvd_blk;
	static dvddiskid dvd_id ATTRIBUTE_ALIGN(32);
	s32 res;

	SYS_Report( "[GC] Init DVD...\n" );
	DVD_Init();
	GC_Diag( "lowmem id '%.6s' arenahi %08x\n", (const char *)0x80000000, (unsigned)*(volatile u32 *)0x80000034 );

	// Booted from hl_gc.iso (Swiss or a real disc): the disc is already spun up. Try a
	// plain read first, with no drive reset and no disc-ID command: Swiss emulates the DVD
	// in software and has no drive reset. Uses libogc's synchronous DVD_ReadPrio
	// (32-byte aligned buffer, 2048-byte multiples). Gated on our disc ID in low memory,
	// which BS2/Swiss set when the DOL really came from hl_gc.iso: a cold drive (DOL
	// started from SD, or the Dolphin harness) fails such a read and then also breaks
	// the reset path, so it must not be tried there.
	if( !memcmp((const void *)0x80000000, "GHLX", 4 ))
	{
		static dvdcmdblk boot_blk;

		s32 r;

		DCInvalidateRange( gc_dvd_bounce, 2048 );
		r = DVD_ReadPrio( &boot_blk, gc_dvd_bounce, 2048, 16LL * 2048LL, 2 );
		GC_Diag( "dvd read16 %d [%02x %.5s] drive %d\n", (int)r, gc_dvd_bounce[0], (const char *)gc_dvd_bounce + 1, (int)DVD_GetDriveStatus( ));
		if( r >= 0 && gc_dvd_bounce[0] == 1 && !memcmp( gc_dvd_bounce + 1, "CD001", 5 ))
		{
			SYS_Report( "[GC] disc boot (GHLX): ISO9660 PVD verified, mounting dvd:/\n" );
			return GC_ISO_Mount( GC_DVD_ReadSectors );
		}
		SYS_Report( "[GC] disc-boot PVD read failed, trying drive reset\n" );
	}

	// Soft reset = firmware restart + spin-up. Required when the DOL was started cold
	// (Swiss / SD loader / Dolphin -e with a disc inserted): the drive otherwise answers
	// every read with "medium changed / motor stopped". Harmless after a disc boot.
	// Avoid DVD_Mount: its drive-unlock/patch step never completes under Dolphin.
	DVD_Reset( DVD_RESETSOFT );

	// A drive must read the disc ID once after reset before it accepts data reads.
	gc_dvd_probe_res = -999;
	if( DVD_ReadDiskID( &dvd_blk, &dvd_id, GC_DVDProbeCB ) < 0 )
		gc_dvd_probe_res = -1;
	res = GC_DVDWait( 5000 );
	if( res < 0 )
	{
		SYS_Report( "[GC] No readable DVD (disc ID %d, status=%d), continuing without DVD\n",
			(int)res, (int)DVD_GetDriveStatus() );
		GC_Diag( "dvd reset+id %d drive %d\n", (int)res, (int)DVD_GetDriveStatus( ));
		return false;
	}
	SYS_Report( "[GC] DVD disc ID %.4s%.2s\n", dvd_id.gamename, dvd_id.company );

	res = GC_DVDReadPVD( &dvd_blk, 2000 );
	if( res < 0 )
	{
		SYS_Report( "[GC] DVD PVD read failed (%d)\n", (int)res );
		GC_Diag( "dvd pvd %d\n", (int)res );
		return false;
	}

	if( gc_dvd_bounce[0] == 1 && memcmp( gc_dvd_bounce + 1, "CD001", 5 ) == 0 )
	{
		SYS_Report( "[GC] ISO9660 PVD verified on DVD, mounting dvd:/\n" );
		return GC_ISO_Mount( GC_DVD_ReadSectors );
	}

	SYS_Report( "[GC] DVD has no ISO9660 data volume\n" );
	return false;
}

static qboolean GC_IsOurImage( const char *path )
{
	char hdr[8];
	int fd = open( path, O_RDONLY );
	qboolean ok;

	if( fd < 0 )
		return false;
	ok = read( fd, hdr, 6 ) == 6 && !memcmp( hdr, "GHLX01", 6 );
	close( fd );
	return ok;
}

static qboolean GC_HasImageExt( const char *name )
{
	size_t len = strlen( name );
	return len > 4 && ( !Q_stricmp( name + len - 4, ".iso" ) || !Q_stricmp( name + len - 4, ".gcm" ));
}

// depth-limited search for an .iso/.gcm whose header says GHLX01
static qboolean GC_FindImage( const char *dir, int depth, char *out, size_t outsize )
{
	DIR *d = opendir( dir );
	struct dirent *e;
	int scanned = 0;
	qboolean found = false;
	char path[256];

	if( !d )
		return false;

	while( !found && ( e = readdir( d )) != NULL && scanned++ < 256 )
	{
		struct stat st;

		if( e->d_name[0] == '.' )
			continue;
		Q_snprintf( path, sizeof( path ), "%s%s%s", dir, dir[strlen( dir ) - 1] == '/' ? "" : "/", e->d_name );
		if( stat( path, &st ) != 0 )
			continue;

		if( S_ISDIR( st.st_mode ))
		{
			if( depth > 0 )
				found = GC_FindImage( path, depth - 1, out, outsize );
		}
		else if( st.st_size > 32 * 1024 * 1024 && GC_HasImageExt( e->d_name ) && GC_IsOurImage( path ))
		{
			Q_strncpy( out, path, outsize );
			found = true;
		}
	}
	closedir( d );
	return found;
}

static qboolean GC_TryMountSDImage( void )
{
	static const char *const roots[] = { "sd:/", "fat:/", "carda:/", "cardb:/", "gcsd2:/" };

	for( size_t i = 0; i < ARRAYSIZE( roots ); i++ )
	{
		if( !GC_DevicePresent( roots[i] ))
			continue;
		if( !GC_FindImage( roots[i], 2, gc_img_path, sizeof( gc_img_path )))
			continue;

		gc_img_fd = open( gc_img_path, O_RDONLY );
		if( gc_img_fd < 0 )
			continue;

		GC_Diag( "sd image %s\n", gc_img_path );
		if( GC_ISO_Mount( GC_DVD_ReadSectors ))
			return true;

		GC_Diag( "sd image mount failed\n" );
		close( gc_img_fd );
		gc_img_fd = -1;
	}
	GC_Diag( "no GHLX01 .iso/.gcm found on SD (searched 2 folders deep)\n" );
	return false;
}

static void GC_DVDMountOnce( void )
{
	if( gc_dvd_tried )
		return;
	gc_dvd_tried = true;

	if( gc_handoff_img[0] )
	{
		// warm reload from an SD image: the disc already failed once, go straight there
		GC_FatInitOnce();
		Q_strncpy( gc_img_path, gc_handoff_img, sizeof( gc_img_path ));
		gc_img_fd = open( gc_img_path, O_RDONLY );
		if( gc_img_fd >= 0 && GC_ISO_Mount( GC_DVD_ReadSectors ))
		{
			GC_Diag( "sd image %s (reload)\n", gc_img_path );
			return;
		}
		if( gc_img_fd >= 0 )
			close( gc_img_fd );
		gc_img_fd = -1;
	}
	if( GC_TryMountDVD( ))
	{
		SYS_Report( "[GC] Mounted dvd:/ ISO9660\n" );
		GC_Diag( "dvd:/ from disc\n" );
		return;
	}

	// the disc did not answer: mount the same image from the SD card as dvd:/
	GC_FatInitOnce();
	if( GC_TryMountSDImage( ))
		SYS_Report( "[GC] Mounted dvd:/ from SD image %s\n", gc_img_path );
}

void GameCube_Init( void )
{
	if( gc_initialized )
		return;

	gc_initialized = true;
	gc_start_ticks = gettime();

	// Initialize VI + XFBs first so Arena1 memory is partitioned cleanly before hunk alloc
	GC_Video_EarlyInit();

	// Forward stdout/stderr to Dolphin OSReport / UART
	SYS_STDIO_Report( true );

	SYS_SetResetCallback( GC_ResetCallback );

	// keep 64 KB back so an out-of-memory Sys_Error can still report
	{
		extern void GC_MemReserve_Init( void );
		GC_MemReserve_Init();
	}

	// Initialize ARAM coalescing allocator early
	GC_ARAM_Init();

	// Initialize GameCube controller ports
	GC_Input_Init();

	// Initialize hybrid storage (DVD + SD/FAT)
	GC_DVDMountOnce();

	GC_FatInitOnce();

	GC_DetectStorageRoots();

	{
		u32 ar_total = 0, ar_used = 0, ar_free = 0, ar_largest = 0;
		u32 arena1_free = SYS_GetArena1Size();
		GC_ARAM_GetStats( &ar_total, &ar_used, &ar_free, &ar_largest );
		SYS_Report( "GameCube MEM1 Arena1 free: %.2f MB (%u bytes), ARAM free: %.2f MB (%u bytes)\n",
			(double)arena1_free / (1024.0 * 1024.0), (unsigned)arena1_free,
			(double)ar_free / (1024.0 * 1024.0), (unsigned)ar_free );
	}
}

void GameCube_Shutdown( void )
{
	if( !gc_initialized )
		return;

	GC_Input_Shutdown();
	GC_ARAM_Shutdown();

	GC_ISO_Unmount();
	GC_RamFS_Shutdown();
	gc_initialized = false;

	if( gc_reset_requested )
		SYS_ResetSystem( SYS_RETURNTOMENU, 0, 0 );
}

const char *GC_GetBaseDir( void )
{
	return gc_basedir;
}

const char *GC_GetWriteDir( void )
{
	return gc_writedir;
}

qboolean GC_IsReadOnly( void )
{
	return gc_readonly;
}

qboolean GameCube_IsReadOnly( void )
{
	return gc_readonly;
}

qboolean GameCube_GetBasePath( char *buf, size_t buflen )
{
	if( !buf || buflen == 0 )
		return false;

	Q_strncpy( buf, gc_writedir, buflen );
	return true;
}

qboolean GC_PollResetRequested( void )
{
	return gc_reset_requested;
}

#if XASH_TIMER == TIMER_GAMECUBE
double Platform_DoubleTime( void )
{
	u64 now = gettime();
	u64 delta = diff_ticks( gc_start_ticks, now );
	return (double)delta / (double)PPC_TIMER_CLOCK;
}

void Platform_Sleep( int msec )
{
	if( msec > 0 )
		usleep((useconds_t)msec * 1000U );
}
#endif // XASH_TIMER == TIMER_GAMECUBE

void Platform_ShellExecute( const char *path, const char *parms )
{
	(void)path;
	(void)parms;
}

#if XASH_MESSAGEBOX == MSGBOX_GAMECUBE
void Platform_MessageBox( const char *title, const char *message, qboolean parentMainWindow )
{
	(void)parentMainWindow;
	SYS_Report( "======================================\n" );
	SYS_Report( "[Xash3D GC] %s: %s\n", title ? title : "Notice", message ? message : "" );
	SYS_Report( "======================================\n" );
	fprintf( stderr, "======================================\n%s: %s\n======================================\n",
		title ? title : "Notice", message ? message : "" );

	if( title && Q_stristr( title, "error" ))
	{
		extern void GC_Video_ShowFatal( const char *title, const char *message );
		static char full[1400];

		Q_snprintf( full, sizeof( full ), "%s\n\n-- boot --\n%s", message ? message : "", gc_diag );
		GC_Video_ShowFatal( title, full );
	}
}
#endif


/*
=================
Warm DOL reload on changelevel

Every level change leaves MEM1 a little more fragmented; on hardware the second
tram ride died with "out of memory" while several MB were still free in holes.
Instead of changing level in place, save the game, stage the DOL's initialised
data section from the disc into ARAM, shut the system down and jump back to the
DOL entry point: text is untouched, .data is restored from ARAM, crt0 clears .bss,
and the heap starts empty again. Nothing above our own arena (Swiss) is touched.
The resume arguments (and the RAM file system, when saves live there) cross the
reload in a reserved block at the top of ARAM.
=================
*/
#define GC_HANDOFF_ARAM      0x00E60000U // top 1.625 MB of 16 MB, kept out of GC_ARAM_Alloc
#define GC_HANDOFF_ARAM_END  0x01000000U
#define GC_HANDOFF_MAGIC     0x47435248U // 'GCRH'
#define GC_HANDOFF_VERSION   3U
#define GC_RELOAD_BOUNCE     ( 0x8000U + 0x800U )

typedef struct
{
	u32  magic, version, sum, nodes;
	u32  pad[4];
	char args[192];
	char cmd[192];
	char oldlevel[64];
	char img[128];   // SD image we were reading the game from ("" = real disc)
	u32  dvdc_aram;  // where the disc cache lived, and which blocks it held
	u32  dvdc_tag[GC_DVDC_SLOTS];
	u8   reserved[2048 - 32 - 192 - 192 - 64 - 128 - 4 - 4 * GC_DVDC_SLOTS];
} gc_handoff_t;

typedef struct
{
	u32  is_dir, size;
	char path[248];
} gc_handoff_node_t;

extern char __sbss_start[]; // the DOL's bss starts at .sbss
extern qboolean GC_RamFS_GetNode( int i, const char **path, qboolean *is_dir, const uint8_t **data, size_t *size );
extern qboolean GC_RamFS_PutNode( const char *norm_path, qboolean is_dir, uint8_t *data, size_t size );
extern int GC_RamFS_MaxNodes( void );

static int  gc_changelevels;     // level changes done in place since this boot
static int  gc_reload_mode = 2;  // 0: -gc_noreload, 1: -gc_reloadonce (from the 2nd change on), 2: always
static char gc_resume_cmd[192];
static char gc_resume_level[64];
static char gc_handoff_args[192];

static u32 GC_Sum( u32 h, const void *data, u32 n )
{
	const u8 *p = (const u8 *)data;
	while( n-- )
		h = ( h ^ *p++ ) * 16777619U;
	return h;
}

static void GC_AR_DMA( u32 dir, void *mram, u32 aram, u32 len )
{
	DCFlushRange( mram, len );
	while( AR_GetDMAStatus( ))
		;
	AR_StartDMA( dir, (u32)mram, aram, len );
	while( AR_GetDMAStatus( ))
		;
	if( dir == AR_ARAMTOMRAM )
		DCInvalidateRange( mram, len );
}

// called first thing at boot: pick up what the previous run left in ARAM
static void GC_HandoffConsume( void )
{
	gc_handoff_t *h = memalign( 32, sizeof( *h ));
	gc_handoff_node_t *nh = memalign( 32, sizeof( *nh ));
	uint8_t *data[64];
	gc_handoff_node_t hdrs[64];
	u32 addr = GC_HANDOFF_ARAM + sizeof( gc_handoff_t ), sum, n = 0, i;
	qboolean ok = true;

	if( !h || !nh )
		goto done;
	GC_AR_DMA( AR_ARAMTOMRAM, h, GC_HANDOFF_ARAM, sizeof( *h ));
	if( h->magic != GC_HANDOFF_MAGIC || h->version != GC_HANDOFF_VERSION || h->nodes > 64 )
		goto done;

	// never replay it: a later reset or power-on must boot normally
	memset( nh, 0, sizeof( *nh ));
	GC_AR_DMA( AR_MRAMTOARAM, nh, GC_HANDOFF_ARAM, sizeof( *nh ));

	sum = GC_Sum( 2166136261U, h->args, sizeof( h->args ) + sizeof( h->cmd ) + sizeof( h->oldlevel ) + sizeof( h->img ));
	for( n = 0; n < h->nodes && ok; n++ )
	{
		u32 len;

		data[n] = NULL;
		GC_AR_DMA( AR_ARAMTOMRAM, nh, addr, sizeof( *nh ));
		addr += sizeof( *nh );
		hdrs[n] = *nh;
		hdrs[n].path[sizeof( hdrs[n].path ) - 1] = '\0';
		sum = GC_Sum( sum, nh, sizeof( *nh ));
		len = ( nh->size + 31U ) & ~31U;
		if( nh->is_dir || !nh->size )
			continue;
		if( addr + len > GC_HANDOFF_ARAM_END || !( data[n] = memalign( 32, len )))
		{
			ok = false;
			break;
		}
		GC_AR_DMA( AR_ARAMTOMRAM, data[n], addr, len );
		addr += len;
		sum = GC_Sum( sum, data[n], nh->size );
	}

	if( !ok || sum != h->sum )
	{
		SYS_Report( "[GC] warm reload: handoff in ARAM is damaged, booting normally\n" );
		for( i = 0; i < n; i++ )
			free( data[i] );
		goto done;
	}

	for( i = 0; i < n; i++ )
	{
		if( !GC_RamFS_PutNode( hdrs[i].path, hdrs[i].is_dir ? true : false, data[i], hdrs[i].size ))
			SYS_Report( "[GC] warm reload: lost %s\n", hdrs[i].path );
	}

	h->args[sizeof( h->args ) - 1] = h->cmd[sizeof( h->cmd ) - 1] = h->oldlevel[sizeof( h->oldlevel ) - 1] = '\0';
	h->img[sizeof( h->img ) - 1] = '\0';
	Q_strncpy( gc_handoff_img, h->img, sizeof( gc_handoff_img ));
	gc_reload_tick = gettime(); // the time base is re-seeded at boot: time this boot only
	GC_Video_SetHeldXFB( h->pad[0] ); // the XFB that still shows LOADING
	gc_dvdc_keep_aram = h->dvdc_aram;
	gc_dvdc_keep_nslots = h->pad[1];
	gc_data_keep_aram = h->pad[2];
	gc_data_keep_valid = h->pad[3];
	memcpy( gc_dvdc_keep_tag, h->dvdc_tag, sizeof( gc_dvdc_keep_tag ));
	GC_Video_HoldBlack( true ); // keep that picture until the new level is on screen (host.c)
	Q_strncpy( gc_handoff_args, h->args, sizeof( gc_handoff_args ));
	Q_strncpy( gc_resume_cmd, h->cmd, sizeof( gc_resume_cmd ));
	Q_strncpy( gc_resume_level, h->oldlevel, sizeof( gc_resume_level ));
	SYS_Report( "[GC] warm reload: resuming with \"%s\" then \"%s\" (%u files)\n", gc_handoff_args, gc_resume_cmd, (unsigned)n );
	GC_Diag( "reload: %s\n", gc_handoff_args );
done:
	free( h );
	free( nh );
}

qboolean GC_WantReloadForChangeLevel( void )
{
	if( gc_reload_mode == 0 )
		return false;

	// default: every level change; `-gc_reloadonce` keeps the first one of a boot in place
	return gc_reload_mode == 2 || gc_changelevels >= 1;
}

// a level change ran in place: count it, and forget a resume command that is now moot
void GC_NoteChangeLevel( void )
{
	gc_changelevels++;
	gc_resume_cmd[0] = '\0';
}

const char *GC_PeekResumeCmd( const char **level )
{
	if( !gc_resume_cmd[0] )
		return NULL;
	*level = gc_resume_level;
	return gc_resume_cmd;
}

// -gc_testchain (tests only): drive c0a0 -> c0a0a -> c0a0b -> c2a5 without the tram rides
const char *GC_TestChainNext( const char *level )
{
	if( !gc_testchain )
		return NULL;
	if( !Q_stricmp( level, "c0a0" ))
		return "changelevel2 c0a0a c0a0toa";
	if( !Q_stricmp( level, "c0a0a" ))
		return "changelevel2 c0a0b c0a0atob";
	if( !Q_stricmp( level, "c0a0b" ))
		return "changelevel c2a5";
	return NULL;
}

void GC_ClearResumeCmd( void )
{
	gc_resume_cmd[0] = '\0';
}

// free MEM1: heap holes + arena the heap has not taken yet
void GC_ReportMem( const char *tag )
{
	struct mallinfo mi = mallinfo();

	SYS_Report( "[GC-MEM] %s: free %u KB (heap holes %u KB + untouched arena %u KB), heap used %u KB\n",
		tag, (unsigned)(( mi.fordblks + SYS_GetArena1Size( )) >> 10 ), (unsigned)( mi.fordblks >> 10 ),
		(unsigned)( SYS_GetArena1Size() >> 10 ), (unsigned)( mi.uordblks >> 10 ));
}

// any byte range of the boot disc (or its SD image), through a sector bounce
static qboolean GC_ReadDiscBytes( u8 *bounce, u32 off, u32 len, u8 *dst )
{
	while( len > 0 )
	{
		u32 skip = off & 2047U;
		u32 n = len < 0x8000U ? len : 0x8000U;
		u32 secs = ( skip + n + 2047U ) / 2048U;

		if( !GC_DVD_ReadDirect( off / 2048U, secs, bounce ))
			return false;
		memcpy( dst, bounce + skip, n );
		dst += n;
		off += n;
		len -= n;
	}
	return true;
}

static u32 GC_BE32( const u8 *p )
{
	return ( (u32)p[0] << 24 ) | ( (u32)p[1] << 16 ) | ( (u32)p[2] << 8 ) | p[3];
}

static void __attribute__(( noinline, noreturn )) GC_ReloadJump( int n, const u32 *addr, const u32 *size, const u32 *aram, u32 entry )
{
	// from here on only registers and this stack frame: .data is being replaced
	for( int i = 0; i < n; i++ )
	{
		DCFlushRange( (void *)addr[i], size[i] );
		while( AR_GetDMAStatus( ))
			;
		AR_StartDMA( AR_ARAMTOMRAM, addr[i], aram[i], size[i] );
		while( AR_GetDMAStatus( ))
			;
		DCInvalidateRange( (void *)addr[i], size[i] );
	}
	*(vu16 *)0xCC00500A = ( *(vu16 *)0xCC00500A & ~( 0x80 | 0x08 )) | 0x20; // ack ARAM DMA irq only
	ICFlashInvalidate();
	((void (*)( void ))entry )();
	for( ;; )
		;
}

// returns only when the reload cannot be done; the caller then changes level in place
void GC_ReloadForChangeLevel( const char *args, const char *cmd, const char *oldlevel )
{
	u8 *bounce = memalign( 32, GC_RELOAD_BOUNCE ), *piece = memalign( 32, 0x8000 );
	gc_handoff_t *h = memalign( 32, sizeof( gc_handoff_t ));
	gc_handoff_node_t *nh = memalign( 32, sizeof( gc_handoff_node_t ));
	u32 addr[11], size[11], aram[11], offs[11], dol, entry, bss, pos = 0, a, sum;
	u64 t_start = gettime();
	int n = 0, nodes = 0;

	// the frozen frame already shows the game's own LOADING plaque: no extra banner

	if( !bounce || !piece || !h || !nh || !gc_dvdc_aram )
		goto fail;

	// the running DOL, as it sits on the disc we booted from
	if( !GC_ReadDiscBytes( bounce, 0, 0x440, piece ) || memcmp( piece, "GHLX01", 6 ))
		goto fail;
	dol = GC_BE32( piece + 0x420 );
	if( !GC_ReadDiscBytes( bounce, dol, 0x100, piece ))
		goto fail;
	entry = GC_BE32( piece + 0xE0 );
	bss = GC_BE32( piece + 0xD8 );
	if( bss != (u32)(uintptr_t)__sbss_start || entry != GC_BE32( piece + 0x48 ))
	{
		SYS_Report( "[GC] warm reload: disc DOL is not the running one\n" );
		goto fail;
	}
	for( int i = 0; i < 11; i++ )
	{
		u32 o = GC_BE32( piece + 0x1C + i * 4 ), ad = GC_BE32( piece + 0x64 + i * 4 ), sz = GC_BE32( piece + 0xAC + i * 4 );

		if( !sz )
			continue;
		if(( ad & 31U ) || ( sz & 31U ) || ad < 0x80003100U || ad + sz > bss )
			goto fail;
		offs[n] = dol + o;
		addr[n] = ad;
		size[n] = sz;
		aram[n] = gc_dvdc_aram + pos;
		pos += sz;
		n++;
	}
	if( !n || pos > gc_dvdc_nslots * GC_DVDC_BLOCK_BYTES )
		goto fail;

	if( gc_data_aram && pos <= GC_DATA_STAGE_BYTES )
	{
		for( int i = 0; i < n; i++ )
			aram[i] = gc_data_aram + ( aram[i] - gc_dvdc_aram );
		if( gc_data_valid != pos )
		{
			for( int i = 0; i < n; i++ )
			{
				for( u32 o = 0; o < size[i]; o += 0x8000U )
				{
					u32 len = size[i] - o < 0x8000U ? size[i] - o : 0x8000U;
					if( !GC_ReadDiscBytes( bounce, offs[i] + o, len, piece ) || !GC_ARAM_Write( aram[i] + o, piece, len ))
					{
						gc_data_valid = 0;
						goto fail;
					}
				}
			}
			gc_data_valid = pos;
		}
		goto staged;
	}

	// stage .data at the TOP of the disc cache's ARAM (the cache fills from slot 0
	// up): forget only the blocks it overwrites, the rest is handed to the new boot
	{
		const u32 cache_bytes = gc_dvdc_nslots * GC_DVDC_BLOCK_BYTES;
		const u32 base = cache_bytes - (( pos + GC_DVDC_BLOCK_BYTES - 1 ) / GC_DVDC_BLOCK_BYTES ) * GC_DVDC_BLOCK_BYTES;

		for( int i = 0; i < n; i++ )
			aram[i] += base;
		for( u32 i = base / GC_DVDC_BLOCK_BYTES; i < gc_dvdc_nslots; i++ )
			gc_dvdc_tag[i] = 0;
	}
	for( int i = 0; i < n; i++ )
	{
		for( u32 o = 0; o < size[i]; o += 0x8000U )
		{
			u32 len = size[i] - o < 0x8000U ? size[i] - o : 0x8000U;
			if( !GC_ReadDiscBytes( bounce, offs[i] + o, len, piece ) || !GC_ARAM_Write( aram[i] + o, piece, len ))
				goto fail;
		}
	}
staged:

	// the handoff: resume arguments + every file of the RAM file system
	memset( h, 0, sizeof( *h ));
	Q_strncpy( h->args, args, sizeof( h->args ));
	Q_strncpy( h->cmd, cmd, sizeof( h->cmd ));
	Q_strncpy( h->oldlevel, oldlevel, sizeof( h->oldlevel ));
	if( gc_img_fd >= 0 )
		Q_strncpy( h->img, gc_img_path, sizeof( h->img ));
	sum = GC_Sum( 2166136261U, h->args, sizeof( h->args ) + sizeof( h->cmd ) + sizeof( h->oldlevel ) + sizeof( h->img ));
	a = GC_HANDOFF_ARAM + sizeof( gc_handoff_t );
	for( int i = 0; i < GC_RamFS_MaxNodes( ) && nodes < 64; i++ )
	{
		const char *path;
		const uint8_t *data;
		qboolean is_dir;
		size_t sz;

		if( !GC_RamFS_GetNode( i, &path, &is_dir, &data, &sz ) || Q_strlen( path ) >= sizeof( nh->path ))
			continue;
		if( !is_dir && sz && !data )
			continue;
		memset( nh, 0, sizeof( *nh ));
		nh->is_dir = is_dir ? 1 : 0;
		nh->size = (u32)sz;
		Q_strncpy( nh->path, path, sizeof( nh->path ));
		if( a + sizeof( *nh ) + (( sz + 31U ) & ~31U ) > GC_HANDOFF_ARAM_END )
		{
			SYS_Report( "[GC] warm reload: RAM saves do not fit the ARAM handoff\n" );
			goto fail;
		}
		if( !GC_ARAM_Write( a, nh, sizeof( *nh )))
			goto fail;
		a += sizeof( *nh );
		sum = GC_Sum( sum, nh, sizeof( *nh ));
		if( sz )
		{
			if( !GC_ARAM_Write( a, data, (u32)sz ))
				goto fail;
			a += ( sz + 31U ) & ~31U;
			sum = GC_Sum( sum, data, (u32)sz );
		}
		nodes++;
	}
	h->magic = GC_HANDOFF_MAGIC;
	h->version = GC_HANDOFF_VERSION;
	h->pad[0] = GC_Video_XFBAddr( ); // the new boot keeps scanning it out if it lands at the same spot
	h->dvdc_aram = gc_dvdc_aram;
	h->pad[1] = gc_dvdc_nslots;
	h->pad[2] = gc_data_aram;
	h->pad[3] = gc_data_valid;
	memcpy( h->dvdc_tag, gc_dvdc_tag, sizeof( h->dvdc_tag ));
	{
		int kept = 0;
		for( int i = 0; i < GC_DVDC_SLOTS; i++ )
			kept += gc_dvdc_tag[i] ? 1 : 0;
		SYS_Report( "[GC] warm reload: staged in %u ms, handing %d cached disc blocks over (cache %u hits / %u misses)\n",
			(unsigned)ticks_to_millisecs( gettime() - t_start ), kept, (unsigned)gc_dvdc_hits, (unsigned)gc_dvdc_misses );
	}
	h->nodes = (u32)nodes;
	h->sum = sum;
	if( !GC_ARAM_Write( GC_HANDOFF_ARAM, h, sizeof( *h )))
		goto fail;

	SYS_Report( "[GC] warm reload: %s -> \"%s\" (%u KB .data staged, %d files)\n", oldlevel, args, (unsigned)( pos >> 10 ), nodes );

	GC_Perf_Write( ); // SD is still mounted

	// quiesce: flush saves to the card, stop audio and video, shut libogc down
	if( gc_img_fd >= 0 )
	{
		close( gc_img_fd );
		gc_img_fd = -1;
	}
	fatUnmount( "sd:" );
	fatUnmount( "fat:" );
	fatUnmount( "carda:" );
	fatUnmount( "cardb:" );
	fatUnmount( "gcsd2:" );
	AUDIO_StopDMA( );
	// no VIDEO_SetBlack: the VI keeps scanning the LOADING picture out of the XFB,
	// which is outside the heap, through the reboot (GC_Video_EarlyInit)
	GC_Video_WriteShownToXFB( );
	GC_Video_Quiesce( );
	GX_AbortFrame( );
	if( __system_argv )
		__system_argv->argvMagic = 0; // the loader's argv strings are gone from the heap
	SYS_ResetSystem( SYS_SHUTDOWN, 0, 0 );
	GC_ReloadJump( n, addr, size, aram, entry );

fail:
	SYS_Report( "[GC] warm reload not possible here\n" );
	free( bounce );
	free( piece );
	free( h );
	free( nh );
}

#endif // XASH_GAMECUBE
