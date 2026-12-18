/*
gc_perf.h - frame-time breakdown for real GameCube hardware (sys_gamecube.c)

Dolphin does not model the Gekko's caches or MEM1 latency, so its timings say
little about the console. Each level's averages are appended to gc_perf.txt in
the save folder when that is on an SD card, at every level change.
*/
#ifndef GC_PERF_H
#define GC_PERF_H

enum
{
	GCP_SERVER,  // Host_ServerFrame (game DLL, physics)
	GCP_CLIENT,  // Host_ClientFrame, everything below included
	GCP_SCREEN,  // SCR_UpdateScreen: world + HUD/2D + present
	GCP_WORLD,   // V_RenderView: the 3D view
	GCP_PRESENT, // RGB565 -> GX tiles and the textured quad
	GCP_VSYNC,   // waiting for the previous frame's XFB copy
	GCP_SOUND,   // SND_UpdateSound: mixing
	GCP_NUM
};

void GC_Perf_Add( int bucket, double secs );
void GC_Perf_Frame( double secs, int counting, const char *map );
void GC_Perf_SetLoadMs( unsigned ms );
void GC_Perf_Write( void );

#endif // GC_PERF_H
