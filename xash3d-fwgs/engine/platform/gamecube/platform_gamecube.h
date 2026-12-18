/*
platform_gamecube.h - Nintendo GameCube platform internal interfaces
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

#pragma once
#ifndef PLATFORM_GAMECUBE_H
#define PLATFORM_GAMECUBE_H

#include "xash3d_types.h"
#include <gctypes.h>
#include <ogc/gx_struct.h>

#ifdef __cplusplus
extern "C" {
#endif

//
// sys_gamecube.c
//
void        GC_RamFS_Init( void );
void        GC_RamFS_Shutdown( void );
const char *GC_GetBaseDir( void );
const char *GC_GetWriteDir( void );
qboolean    GC_IsReadOnly( void );
qboolean    GC_PollResetRequested( void );

//
// iso_gamecube.c (read-only ISO9660/Joliet "dvd:" devoptab, no heap use)
//
typedef bool (*gc_iso_read_fn)( u32 sector, u32 count, void *buffer );
qboolean    GC_ISO_Mount( gc_iso_read_fn reader );
void        GC_ISO_Unmount( void );

//
// vid_gamecube.c
//
void        GC_Video_EarlyInit( void );
GXRModeObj *GC_Video_GetRMode( void );
void       *GC_Video_GetXFB( int idx );
void        GC_Video_HoldBlack( qboolean hold );
qboolean    GC_Video_IsHeldBlack( void );
void        GC_Video_SetHeldXFB( u32 addr );
u32         GC_Video_XFBAddr( void );
void        GC_Video_ShowLoading( void );
void        GC_Video_Quiesce( void );
void        GC_Video_WriteShownToXFB( void );

//
// s_gamecube.c (16 MB ARAM sound sample pool)
//
void        GC_ARAM_Init( void );
void        GC_ARAM_Shutdown( void );
u32         GC_ARAM_Alloc( u32 size_bytes );
void        GC_ARAM_Free( u32 aram_addr );
qboolean    GC_ARAM_Write( u32 aram_addr, const void *src, u32 len );
qboolean    GC_ARAM_Read( void *dst, u32 aram_addr, u32 len );
void        GC_ARAM_GetStats( u32 *total, u32 *used, u32 *free_bytes, u32 *largest_free );

//
// in_gamecube.c
//
void        GC_Input_Init( void );
void        GC_Input_Shutdown( void );

#ifdef __cplusplus
}
#endif

#endif // PLATFORM_GAMECUBE_H
