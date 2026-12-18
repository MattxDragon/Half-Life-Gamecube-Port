/*
memtrace_gamecube.c - optional MEM1 heap tracer for the GameCube port
Copyright (C) 2026 Xash3D FWGS contributors

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

Build with `make -f Makefile.gamecube GC_MEMTRACE=1`: the linker then routes
malloc/calloc/realloc/memalign/free through the wrappers below, which keep a
table of every live allocation >= GC_MEMTRACE_MIN bytes and its caller.
GC_MemTrace_Dump() prints that table to OSReport; resolve the caller addresses
with powerpc-eabi-addr2line -f -e build_gc/xash_gc.elf.
*/

#include <stddef.h>
#include <stdint.h>
#include <malloc.h>
#include <stdlib.h>
#include <ogc/system.h>

#if GC_MEMTRACE

#define GC_MEMTRACE_MIN   ( 16 * 1024 )
#define GC_MEMTRACE_SLOTS 512

void *__real_malloc( size_t size );
void *__real_calloc( size_t n, size_t size );
void *__real_realloc( void *ptr, size_t size );
void *__real_memalign( size_t align, size_t size );
void  __real_free( void *ptr );

typedef struct
{
	void  *ptr;
	size_t size;
	void  *caller;
} gc_memtrace_t;

static gc_memtrace_t gc_mt[GC_MEMTRACE_SLOTS];

static void GC_MT_Add( void *ptr, size_t size, void *caller )
{
	if( !ptr || size < GC_MEMTRACE_MIN )
		return;
	for( int i = 0; i < GC_MEMTRACE_SLOTS; i++ )
	{
		if( !gc_mt[i].ptr )
		{
			gc_mt[i].ptr = ptr;
			gc_mt[i].size = size;
			gc_mt[i].caller = caller;
			return;
		}
	}
}

static void GC_MT_Remove( void *ptr )
{
	if( !ptr )
		return;
	for( int i = 0; i < GC_MEMTRACE_SLOTS; i++ )
	{
		if( gc_mt[i].ptr == ptr )
		{
			gc_mt[i].ptr = NULL;
			return;
		}
	}
}

void *__wrap_malloc( size_t size )
{
	void *p = __real_malloc( size );
	GC_MT_Add( p, size, __builtin_return_address( 0 ));
	return p;
}

void *__wrap_calloc( size_t n, size_t size )
{
	void *p = __real_calloc( n, size );
	GC_MT_Add( p, n * size, __builtin_return_address( 0 ));
	return p;
}

void *__wrap_realloc( void *ptr, size_t size )
{
	void *p = __real_realloc( ptr, size );
	if( p || !size )
		GC_MT_Remove( ptr );
	GC_MT_Add( p, size, __builtin_return_address( 0 ));
	return p;
}

void *__wrap_memalign( size_t align, size_t size )
{
	void *p = __real_memalign( align, size );
	GC_MT_Add( p, size, __builtin_return_address( 0 ));
	return p;
}

void __wrap_free( void *ptr )
{
	GC_MT_Remove( ptr );
	__real_free( ptr );
}

void GC_MemTrace_Dump( const char *tag )
{
	struct mallinfo mi = mallinfo();
	size_t total = 0;

	SYS_Report( "[MEMTRACE] ---- %s: heap used %d KB, free-in-heap %d KB, Arena1 left %u KB ----\n",
		tag, mi.uordblks >> 10, mi.fordblks >> 10, (unsigned)( SYS_GetArena1Size() >> 10 ));
	for( int i = 0; i < GC_MEMTRACE_SLOTS; i++ )
	{
		if( gc_mt[i].ptr )
		{
			SYS_Report( "[MEMTRACE] %7u KB caller=0x%08x\n", (unsigned)( gc_mt[i].size >> 10 ), (unsigned)(uintptr_t)gc_mt[i].caller );
			total += gc_mt[i].size;
		}
	}
	SYS_Report( "[MEMTRACE] ---- %u KB in tracked blocks >= %u KB ----\n", (unsigned)( total >> 10 ), GC_MEMTRACE_MIN >> 10 );
}

#else // !GC_MEMTRACE

void GC_MemTrace_Dump( const char *tag )
{
	struct mallinfo mi = mallinfo();
	SYS_Report( "[MEM] %s: heap used %d KB, free-in-heap %d KB, Arena1 left %u KB\n",
		tag, mi.uordblks >> 10, mi.fordblks >> 10, (unsigned)( SYS_GetArena1Size() >> 10 ));
}

#endif // GC_MEMTRACE

// Emergency reserve: released first thing in Sys_Error so the OOM report
// (vsnprintf, Mem_PrintList) still has heap to work with.
static void *gc_mem_reserve = NULL;

void GC_MemReserve_Init( void )
{
	if( !gc_mem_reserve )
		gc_mem_reserve = malloc( 64 * 1024 );
}

void GC_MemReserve_Release( void )
{
	if( gc_mem_reserve )
	{
		free( gc_mem_reserve );
		gc_mem_reserve = NULL;
	}
}

// Walk the PowerPC EABI back chain (r1) and print return addresses;
// resolve with powerpc-eabi-addr2line -f -e build_gc/xash_gc.elf
void GC_PrintBacktrace( void )
{
	uint32_t *sp;
	__asm__ volatile( "mr %0, 1" : "=r"( sp ));
	SYS_Report( "[BT]" );
	for( int i = 0; i < 24 && sp; i++ )
	{
		uint32_t *next = (uint32_t *)sp[0];
		if( !next || (uintptr_t)next <= (uintptr_t)sp || ((uintptr_t)next & 3 ))
			break;
		SYS_Report( " 0x%08x", (unsigned)next[1] ); // saved LR of the caller frame
		sp = next;
	}
	SYS_Report( "\n" );
}

// Hang watchdog: the host loop calls GC_Watchdog_Tick() every frame. If no tick
// arrives for 4 s, the alarm callback (running on the interrupted thread's stack)
// prints that stack's back chain once, so a stalled frame can be located.
#include <time.h>
static volatile uint32_t gc_wd_ticks = 0;
static uint32_t gc_wd_last = 0;
static int gc_wd_stalled = 0;
static int gc_wd_reported = 0;
static syswd_t gc_wd_alarm;

static void GC_Watchdog_Alarm( syswd_t alarm, void *arg )
{
	(void)alarm;
	(void)arg;
	if( gc_wd_ticks != gc_wd_last )
	{
		gc_wd_last = gc_wd_ticks;
		gc_wd_stalled = 0;
		gc_wd_reported = 0;
		return;
	}
	if( ++gc_wd_stalled >= 10 && !gc_wd_reported )
	{
		// IRQs run on their own stack, so the back chain stops at the handler. The
		// interrupted thread's SRR0/LR sit in the context saved on this stack:
		// report every word above sp that looks like a code address.
		uint32_t *sp;
		int n = 0;
		__asm__ volatile( "mr %0, 1" : "=r"( sp ));
		gc_wd_reported = 1;
		SYS_Report( "[WATCHDOG] main loop stalled for %d s at frame %u\n", gc_wd_stalled, (unsigned)gc_wd_ticks );
		SYS_Report( "[BT]" );
		for( int i = 0; i < 1024 && n < 48; i++ )
		{
			uint32_t v = sp[i];
			if( v >= 0x80003100U && v < 0x80380000U && !( v & 3 ))
			{
				SYS_Report( " 0x%08x", (unsigned)v );
				n++;
			}
		}
		SYS_Report( "\n" );
	}
}

void GC_Watchdog_Tick( void )
{
	gc_wd_ticks++;
}

void GC_Watchdog_Init( void )
{
	struct timespec start = { 1, 0 }, period = { 1, 0 };
	if( SYS_CreateAlarm( &gc_wd_alarm ) == 0 )
		SYS_SetPeriodicAlarm( gc_wd_alarm, &start, &period, GC_Watchdog_Alarm, NULL );
}

