/*
ramfs_gamecube.c - lightweight in-memory devoptab fallback when booted from read-only DVD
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

#include <sys/iosupport.h>
#include <sys/stat.h>
#include <sys/dirent.h>
#include <fcntl.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define GC_RAMFS_MAX_NODES 64
#define GC_RAMFS_MAX_BYTES ( 1536 * 1024 ) // 1.5 MB cap inside MEM1

typedef struct gc_ram_node_s
{
	qboolean used;
	qboolean is_dir;
	char     path[256];
	uint8_t *data;
	size_t   size;
	size_t   capacity;
	time_t   mtime;
} gc_ram_node_t;

typedef struct gc_ram_fd_s
{
	int      node_idx;
	int      flags;
	off_t    pos;
} gc_ram_fd_t;

typedef struct gc_ram_dir_s
{
	char     prefix[256];
	size_t   prefix_len;
	int      cursor;
} gc_ram_dir_t;

static gc_ram_node_t gc_ram_nodes[GC_RAMFS_MAX_NODES];
static size_t gc_ram_total_bytes = 0;
static qboolean gc_ram_mounted = false;

static void GC_RamFS_Normalize( const char *in, char *out, size_t out_size )
{
	const char *p = in;
	size_t len = 0;

	if( p )
	{
		const char *colon = strchr( p, ':' );
		if( colon )
			p = colon + 1;
	}

	while( p && *p == '/' )
		p++;

	out[0] = '/';
	len = 1;

	while( p && *p && len + 1 < out_size )
	{
		char c = ( *p == '\\' ) ? '/' : *p;
		if( c == '/' && out[len - 1] == '/' )
		{
			p++;
			continue;
		}
		out[len++] = c;
		p++;
	}

	while( len > 1 && out[len - 1] == '/' )
		len--;

	out[len] = '\0';
}

static int GC_RamFS_FindNode( const char *norm_path )
{
	for( int i = 0; i < GC_RAMFS_MAX_NODES; i++ )
	{
		if( gc_ram_nodes[i].used && !strcasecmp( gc_ram_nodes[i].path, norm_path ))
			return i;
	}
	return -1;
}

static int GC_RamFS_AllocNode( const char *norm_path, qboolean is_dir )
{
	for( int i = 0; i < GC_RAMFS_MAX_NODES; i++ )
	{
		if( !gc_ram_nodes[i].used )
		{
			memset( &gc_ram_nodes[i], 0, sizeof( gc_ram_nodes[i] ));
			gc_ram_nodes[i].used = true;
			gc_ram_nodes[i].is_dir = is_dir;
			gc_ram_nodes[i].mtime = time( NULL );
			Q_strncpy( gc_ram_nodes[i].path, norm_path, sizeof( gc_ram_nodes[i].path ));
			return i;
		}
	}
	return -1;
}

static void GC_RamFS_FillStat( const gc_ram_node_t *node, struct stat *st )
{
	memset( st, 0, sizeof( *st ));
	st->st_mode = node->is_dir ? ( S_IFDIR | 0755 ) : ( S_IFREG | 0644 );
	st->st_nlink = 1;
	st->st_size = (off_t)node->size;
	st->st_mtime = node->mtime;
	st->st_ctime = node->mtime;
	st->st_atime = node->mtime;
}

static int GC_RamFS_Open( struct _reent *r, void *fileStruct, const char *path, int flags, int mode )
{
	gc_ram_fd_t *fd = (gc_ram_fd_t *)fileStruct;
	char norm[256];
	int idx;
	(void)mode;

	GC_RamFS_Normalize( path, norm, sizeof( norm ));
	idx = GC_RamFS_FindNode( norm );

	if( idx < 0 )
	{
		if( !( flags & O_CREAT ))
		{
			r->_errno = ENOENT;
			return -1;
		}
		idx = GC_RamFS_AllocNode( norm, false );
		if( idx < 0 )
		{
			r->_errno = ENOSPC;
			return -1;
		}
	}
	else if( gc_ram_nodes[idx].is_dir )
	{
		r->_errno = EISDIR;
		return -1;
	}
	else if(( flags & ( O_CREAT | O_EXCL )) == ( O_CREAT | O_EXCL ))
	{
		r->_errno = EEXIST;
		return -1;
	}

	if(( flags & O_TRUNC ) && gc_ram_nodes[idx].data )
	{
		gc_ram_total_bytes -= gc_ram_nodes[idx].capacity;
		free( gc_ram_nodes[idx].data );
		gc_ram_nodes[idx].data = NULL;
		gc_ram_nodes[idx].size = 0;
		gc_ram_nodes[idx].capacity = 0;
	}

	fd->node_idx = idx;
	fd->flags = flags;
	fd->pos = ( flags & O_APPEND ) ? (off_t)gc_ram_nodes[idx].size : 0;
	return 0;
}

static int GC_RamFS_Close( struct _reent *r, void *fd )
{
	(void)r;
	(void)fd;
	return 0;
}

static ssize_t GC_RamFS_Write( struct _reent *r, void *fileStruct, const char *ptr, size_t len )
{
	gc_ram_fd_t *fd = (gc_ram_fd_t *)fileStruct;
	gc_ram_node_t *node = &gc_ram_nodes[fd->node_idx];
	size_t end_pos;

	if( !node->used || node->is_dir )
	{
		r->_errno = EBADF;
		return -1;
	}

	if( len == 0 )
		return 0;

	if( fd->flags & O_APPEND )
		fd->pos = (off_t)node->size;

	end_pos = (size_t)fd->pos + len;
	if( end_pos > node->capacity )
	{
		size_t new_cap = ( end_pos + 1023U ) & ~1023U;
		size_t delta = new_cap - node->capacity;
		uint8_t *new_buf;

		if( gc_ram_total_bytes + delta > GC_RAMFS_MAX_BYTES )
		{
			r->_errno = ENOSPC;
			return -1;
		}

		new_buf = (uint8_t *)realloc( node->data, new_cap );
		if( !new_buf )
		{
			r->_errno = ENOMEM;
			return -1;
		}

		if( new_cap > node->capacity )
			memset( new_buf + node->capacity, 0, new_cap - node->capacity );

		node->data = new_buf;
		node->capacity = new_cap;
		gc_ram_total_bytes += delta;
	}

	memcpy( node->data + fd->pos, ptr, len );
	fd->pos += (off_t)len;
	if((size_t)fd->pos > node->size )
		node->size = (size_t)fd->pos;
	node->mtime = time( NULL );
	return (ssize_t)len;
}

static ssize_t GC_RamFS_Read( struct _reent *r, void *fileStruct, char *ptr, size_t len )
{
	gc_ram_fd_t *fd = (gc_ram_fd_t *)fileStruct;
	gc_ram_node_t *node = &gc_ram_nodes[fd->node_idx];
	size_t avail;

	if( !node->used || node->is_dir )
	{
		r->_errno = EBADF;
		return -1;
	}

	if((size_t)fd->pos >= node->size )
		return 0;

	avail = node->size - (size_t)fd->pos;
	if( len > avail )
		len = avail;

	memcpy( ptr, node->data + fd->pos, len );
	fd->pos += (off_t)len;
	return (ssize_t)len;
}

static off_t GC_RamFS_Seek( struct _reent *r, void *fileStruct, off_t pos, int dir )
{
	gc_ram_fd_t *fd = (gc_ram_fd_t *)fileStruct;
	gc_ram_node_t *node = &gc_ram_nodes[fd->node_idx];
	off_t target;

	switch( dir )
	{
	case SEEK_SET: target = pos; break;
	case SEEK_CUR: target = fd->pos + pos; break;
	case SEEK_END: target = (off_t)node->size + pos; break;
	default:
		r->_errno = EINVAL;
		return -1;
	}

	if( target < 0 )
	{
		r->_errno = EINVAL;
		return -1;
	}

	fd->pos = target;
	return target;
}

static int GC_RamFS_Fstat( struct _reent *r, void *fileStruct, struct stat *st )
{
	gc_ram_fd_t *fd = (gc_ram_fd_t *)fileStruct;
	(void)r;
	GC_RamFS_FillStat( &gc_ram_nodes[fd->node_idx], st );
	return 0;
}

static int GC_RamFS_Stat( struct _reent *r, const char *file, struct stat *st )
{
	char norm[256];
	int idx;

	GC_RamFS_Normalize( file, norm, sizeof( norm ));
	idx = GC_RamFS_FindNode( norm );
	if( idx < 0 )
	{
		r->_errno = ENOENT;
		return -1;
	}

	GC_RamFS_FillStat( &gc_ram_nodes[idx], st );
	return 0;
}

static int GC_RamFS_Unlink( struct _reent *r, const char *name )
{
	char norm[256];
	int idx;

	GC_RamFS_Normalize( name, norm, sizeof( norm ));
	idx = GC_RamFS_FindNode( norm );
	if( idx < 0 || !strcmp( norm, "/" ))
	{
		r->_errno = ENOENT;
		return -1;
	}

	if( gc_ram_nodes[idx].data )
	{
		gc_ram_total_bytes -= gc_ram_nodes[idx].capacity;
		free( gc_ram_nodes[idx].data );
	}
	memset( &gc_ram_nodes[idx], 0, sizeof( gc_ram_nodes[idx] ));
	return 0;
}

static int GC_RamFS_Chdir( struct _reent *r, const char *name )
{
	(void)r;
	(void)name;
	return 0;
}

static int GC_RamFS_Rename( struct _reent *r, const char *oldName, const char *newName )
{
	char old_norm[256], new_norm[256];
	int old_idx, dst_idx;

	GC_RamFS_Normalize( oldName, old_norm, sizeof( old_norm ));
	GC_RamFS_Normalize( newName, new_norm, sizeof( new_norm ));

	old_idx = GC_RamFS_FindNode( old_norm );
	if( old_idx < 0 )
	{
		r->_errno = ENOENT;
		return -1;
	}

	dst_idx = GC_RamFS_FindNode( new_norm );
	if( dst_idx >= 0 && dst_idx != old_idx )
	{
		if( gc_ram_nodes[dst_idx].data )
		{
			gc_ram_total_bytes -= gc_ram_nodes[dst_idx].capacity;
			free( gc_ram_nodes[dst_idx].data );
		}
		memset( &gc_ram_nodes[dst_idx], 0, sizeof( gc_ram_nodes[dst_idx] ));
	}

	Q_strncpy( gc_ram_nodes[old_idx].path, new_norm, sizeof( gc_ram_nodes[old_idx].path ));
	return 0;
}

static int GC_RamFS_Mkdir( struct _reent *r, const char *path, int mode )
{
	char norm[256];
	int idx;
	(void)mode;

	GC_RamFS_Normalize( path, norm, sizeof( norm ));
	idx = GC_RamFS_FindNode( norm );
	if( idx >= 0 )
	{
		if( gc_ram_nodes[idx].is_dir )
			return 0;
		r->_errno = EEXIST;
		return -1;
	}

	if( GC_RamFS_AllocNode( norm, true ) < 0 )
	{
		r->_errno = ENOSPC;
		return -1;
	}
	return 0;
}

static DIR_ITER *GC_RamFS_DirOpen( struct _reent *r, DIR_ITER *dirState, const char *path )
{
	gc_ram_dir_t *d = (gc_ram_dir_t *)dirState->dirStruct;
	char norm[256];
	int idx;

	GC_RamFS_Normalize( path, norm, sizeof( norm ));
	idx = GC_RamFS_FindNode( norm );
	if( idx < 0 || !gc_ram_nodes[idx].is_dir )
	{
		r->_errno = ENOTDIR;
		return NULL;
	}

	Q_strncpy( d->prefix, norm, sizeof( d->prefix ));
	d->prefix_len = strlen( d->prefix );
	d->cursor = 0;
	return dirState;
}

static int GC_RamFS_DirReset( struct _reent *r, DIR_ITER *dirState )
{
	gc_ram_dir_t *d = (gc_ram_dir_t *)dirState->dirStruct;
	(void)r;
	d->cursor = 0;
	return 0;
}

static int GC_RamFS_DirNext( struct _reent *r, DIR_ITER *dirState, char *filename, struct stat *filestat )
{
	gc_ram_dir_t *d = (gc_ram_dir_t *)dirState->dirStruct;
	(void)r;

	while( d->cursor < GC_RAMFS_MAX_NODES )
	{
		const gc_ram_node_t *node = &gc_ram_nodes[d->cursor++];
		const char *child = NULL;

		if( !node->used )
			continue;

		if( !strcmp( d->prefix, "/" ))
		{
			if( !strcmp( node->path, "/" ))
				continue;
			child = node->path + 1;
		}
		else
		{
			if( strncasecmp( node->path, d->prefix, d->prefix_len ) != 0 )
				continue;
			if( node->path[d->prefix_len] != '/' )
				continue;
			child = node->path + d->prefix_len + 1;
		}

		// Only return immediate children of prefix
		if( !child[0] || strchr( child, '/' ) != NULL )
			continue;

		Q_strncpy( filename, child, NAME_MAX );
		if( filestat )
			GC_RamFS_FillStat( node, filestat );
		return 0;
	}

	return -1;
}

static int GC_RamFS_DirClose( struct _reent *r, DIR_ITER *dirState )
{
	(void)r;
	(void)dirState;
	return 0;
}

static int GC_RamFS_Fsync( struct _reent *r, void *fd )
{
	(void)r;
	(void)fd;
	return 0;
}

static const devoptab_t gc_ram_devoptab = {
	.name = "ram",
	.structSize = sizeof( gc_ram_fd_t ),
	.open_r = GC_RamFS_Open,
	.close_r = GC_RamFS_Close,
	.write_r = GC_RamFS_Write,
	.read_r = GC_RamFS_Read,
	.seek_r = GC_RamFS_Seek,
	.fstat_r = GC_RamFS_Fstat,
	.stat_r = GC_RamFS_Stat,
	.unlink_r = GC_RamFS_Unlink,
	.chdir_r = GC_RamFS_Chdir,
	.rename_r = GC_RamFS_Rename,
	.mkdir_r = GC_RamFS_Mkdir,
	.dirStateSize = sizeof( gc_ram_dir_t ),
	.diropen_r = GC_RamFS_DirOpen,
	.dirreset_r = GC_RamFS_DirReset,
	.dirnext_r = GC_RamFS_DirNext,
	.dirclose_r = GC_RamFS_DirClose,
	.fsync_r = GC_RamFS_Fsync,
};

void GC_RamFS_Init( void )
{
	if( gc_ram_mounted )
		return;

	memset( gc_ram_nodes, 0, sizeof( gc_ram_nodes ));
	gc_ram_total_bytes = 0;
	GC_RamFS_AllocNode( "/", true );
	AddDevice( &gc_ram_devoptab );
	gc_ram_mounted = true;
}

// warm-reload handoff: walk the nodes (index 0..GC_RAMFS_MAX_NODES-1) ...
qboolean GC_RamFS_GetNode( int i, const char **path, qboolean *is_dir, const uint8_t **data, size_t *size )
{
	if( !gc_ram_mounted || i < 0 || i >= GC_RAMFS_MAX_NODES || !gc_ram_nodes[i].used )
		return false;
	*path = gc_ram_nodes[i].path;
	*is_dir = gc_ram_nodes[i].is_dir;
	*data = gc_ram_nodes[i].data;
	*size = gc_ram_nodes[i].is_dir ? 0 : gc_ram_nodes[i].size;
	return true;
}

int GC_RamFS_MaxNodes( void )
{
	return GC_RAMFS_MAX_NODES;
}

// ... and put them back after the reload; takes ownership of data (malloc'd)
qboolean GC_RamFS_PutNode( const char *norm_path, qboolean is_dir, uint8_t *data, size_t size )
{
	int idx;

	GC_RamFS_Init();
	idx = GC_RamFS_FindNode( norm_path );
	if( idx < 0 )
		idx = GC_RamFS_AllocNode( norm_path, is_dir );
	if( idx < 0 || gc_ram_nodes[idx].is_dir != is_dir || gc_ram_total_bytes + size > GC_RAMFS_MAX_BYTES )
	{
		free( data );
		return false;
	}
	if( !is_dir )
	{
		gc_ram_total_bytes -= gc_ram_nodes[idx].capacity;
		free( gc_ram_nodes[idx].data );
		gc_ram_nodes[idx].data = data;
		gc_ram_nodes[idx].size = size;
		gc_ram_nodes[idx].capacity = size;
		gc_ram_total_bytes += size;
	}
	return true;
}

void GC_RamFS_Shutdown( void )
{
	if( !gc_ram_mounted )
		return;

	RemoveDevice( "ram:" );
	for( int i = 0; i < GC_RAMFS_MAX_NODES; i++ )
	{
		if( gc_ram_nodes[i].used && gc_ram_nodes[i].data )
			free( gc_ram_nodes[i].data );
	}
	memset( gc_ram_nodes, 0, sizeof( gc_ram_nodes ));
	gc_ram_total_bytes = 0;
	gc_ram_mounted = false;
}

#endif // XASH_GAMECUBE
