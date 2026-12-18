/*
iso_gamecube.c - zero-heap read-only ISO9660/Joliet devoptab ("dvd:") for GameCube
Copyright (C) 2026 Xash3D FWGS contributors

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

Replaces libiso9660, which allocates a fresh directory-entry table on every
directory read and never releases it: each file probe on dvd: leaked 20-30 KB
of MEM1, so loading a map exhausted the heap. This driver keeps no per-directory
heap state at all. It walks directory records on demand through the sector
reader it is given (the ARAM-cached DVD reader), with a tiny MEM1 cache of
recently resolved directories.
*/

#include "platform/platform.h"
#if XASH_GAMECUBE

#include <sys/iosupport.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <errno.h>
#include <string.h>
#include <ctype.h>
#include <limits.h>
#ifndef NAME_MAX
#define NAME_MAX 255
#endif
#include <gccore.h>
#include "platform_gamecube.h"
#include "miniz.h"

#define ISO_SECTOR        2048U
#define ISO_NAME_MAX      256
#define ISO_DIRCACHE      16
#define ISO_DIRCACHE_PATH 128

typedef struct
{
	u32      lba;
	u32      size;
	qboolean is_dir;
	u32      usize; // GCZ-compressed file: uncompressed size (0 = stored plain)
} iso_entry_t;

typedef struct
{
	u32 lba;
	u32 size;
	u32 pos;
	u32 usize;
} iso_file_t;

/*
GCZ (mk_gc_iso.py): big files are stored deflated in 32 KB chunks, each starting on
a sector, behind a table of (start, compressed length). The directory record's
System Use field ("GZ" + size) gives the real size, so stat/seek see the plain
file. A level load reads far fewer sectors and the ARAM disc cache holds more.
*/
#define GCZ_CHUNK 32768U
static u8 gcz_in[GCZ_CHUNK] ATTRIBUTE_ALIGN( 32 );   // one chunk as stored on disc
static u8 gcz_out[GCZ_CHUNK] ATTRIBUTE_ALIGN( 32 );  // last chunk decoded for partial reads
static u32 gcz_out_lba = 0xFFFFFFFFU, gcz_out_chunk = 0;
static tinfl_decompressor gcz_inflator;

typedef struct
{
	u32 lba;
	u32 size;
	u32 offset; // byte offset inside the directory extent
} iso_dir_t;

typedef struct
{
	char path[ISO_DIRCACHE_PATH];
	iso_entry_t ent;
	u32 stamp;
} iso_dircache_t;

static gc_iso_read_fn iso_read = NULL;
static iso_entry_t iso_root;
static qboolean iso_joliet = false;
static qboolean iso_mounted = false;

static u8 iso_sec[ISO_SECTOR] ATTRIBUTE_ALIGN( 32 );
static u32 iso_sec_lba = 0xFFFFFFFFU;

static iso_dircache_t iso_dircache[ISO_DIRCACHE];
static u32 iso_dircache_clock = 0;

static const u8 *ISO_Sector( u32 lba )
{
	if( lba != iso_sec_lba )
	{
		iso_sec_lba = 0xFFFFFFFFU;
		if( !iso_read( lba, 1, iso_sec ))
			return NULL;
		iso_sec_lba = lba;
	}
	return iso_sec;
}

static u32 ISO_LE32( const u8 *p )
{
	return (u32)p[0] | ((u32)p[1] << 8 ) | ((u32)p[2] << 16 ) | ((u32)p[3] << 24 );
}

// decode a directory record name into plain ASCII: Joliet UCS-2BE, ";1" version and trailing '.' stripped
static void ISO_DecodeName( const u8 *rec, char *out, size_t outsize )
{
	int len = rec[32];
	const u8 *name = rec + 33;
	size_t n = 0;

	if( iso_joliet )
	{
		for( int i = 0; i + 1 < len && n + 1 < outsize; i += 2 )
			out[n++] = name[i] ? '?' : (char)name[i + 1];
	}
	else
	{
		for( int i = 0; i < len && n + 1 < outsize; i++ )
			out[n++] = (char)name[i];
	}
	out[n] = '\0';

	char *semi = strchr( out, ';' );
	if( semi )
		*semi = '\0';
	n = strlen( out );
	if( n > 1 && out[n - 1] == '.' )
		out[n - 1] = '\0';
}

// iterate the records of a directory extent; returns false at the end
static qboolean ISO_NextRecord( iso_dir_t *d, iso_entry_t *ent, char *name, size_t namesize )
{
	while( d->offset < d->size )
	{
		u32 sec = d->lba + d->offset / ISO_SECTOR;
		u32 off = d->offset % ISO_SECTOR;
		const u8 *buf = ISO_Sector( sec );
		const u8 *rec;

		if( !buf )
			return false;

		rec = buf + off;
		if( off + 33 > ISO_SECTOR || rec[0] == 0 )
		{
			// records never span sectors: zero padding means "next sector"
			d->offset = ( d->offset / ISO_SECTOR + 1 ) * ISO_SECTOR;
			continue;
		}

		d->offset += rec[0];

		if( rec[32] == 1 && ( rec[33] == 0 || rec[33] == 1 ))
			continue; // "." and ".."

		ent->lba = ISO_LE32( rec + 2 );
		ent->size = ISO_LE32( rec + 10 );
		ent->is_dir = ( rec[25] & 0x02 ) ? true : false;
		ent->usize = 0;
		{
			const u32 su = 33U + rec[32] + (( rec[32] & 1U ) ? 0U : 1U );
			if( rec[0] >= su + 6U && rec[su] == 'G' && rec[su + 1] == 'Z' )
				ent->usize = ((u32)rec[su + 2] << 24 ) | ((u32)rec[su + 3] << 16 ) | ((u32)rec[su + 4] << 8 ) | rec[su + 5];
		}
		ISO_DecodeName( rec, name, namesize );
		return true;
	}
	return false;
}

static qboolean ISO_FindInDir( const iso_entry_t *dir, const char *name, size_t namelen, iso_entry_t *out )
{
	iso_dir_t d = { dir->lba, dir->size, 0 };
	char entname[ISO_NAME_MAX];

	while( ISO_NextRecord( &d, out, entname, sizeof( entname )))
	{
		if( strlen( entname ) == namelen && !Q_strnicmp( entname, name, namelen ))
			return true;
	}
	return false;
}

static const char *ISO_StripDevice( const char *path )
{
	const char *colon = strchr( path, ':' );
	if( colon )
		path = colon + 1;
	while( *path == '/' )
		path++;
	return path;
}

static int ISO_DirCacheFind( const char *path, size_t len, iso_entry_t *out )
{
	for( int i = 0; i < ISO_DIRCACHE; i++ )
	{
		if( iso_dircache[i].stamp && strlen( iso_dircache[i].path ) == len && !Q_strnicmp( iso_dircache[i].path, path, len ))
		{
			iso_dircache[i].stamp = ++iso_dircache_clock;
			*out = iso_dircache[i].ent;
			return 1;
		}
	}
	return 0;
}

static void ISO_DirCacheAdd( const char *path, size_t len, const iso_entry_t *ent )
{
	int victim = 0;

	if( len >= ISO_DIRCACHE_PATH )
		return;
	for( int i = 0; i < ISO_DIRCACHE; i++ )
	{
		if( iso_dircache[i].stamp < iso_dircache[victim].stamp )
			victim = i;
	}
	memcpy( iso_dircache[victim].path, path, len );
	iso_dircache[victim].path[len] = '\0';
	iso_dircache[victim].ent = *ent;
	iso_dircache[victim].stamp = ++iso_dircache_clock;
}

// resolve "dvd:/a/b/c" to its directory record
static qboolean ISO_Lookup( const char *fullpath, iso_entry_t *out )
{
	const char *path = ISO_StripDevice( fullpath );
	const char *p = path;
	const char *last_slash;
	iso_entry_t cur = iso_root;
	size_t pathlen = strlen( path );

	while( pathlen > 0 && path[pathlen - 1] == '/' )
		pathlen--;

	if( pathlen == 0 )
	{
		*out = iso_root;
		return true;
	}

	// start from the deepest cached parent directory
	for( last_slash = path + pathlen; last_slash > path; last_slash-- )
	{
		if( *last_slash == '/' && ISO_DirCacheFind( path, (size_t)( last_slash - path ), &cur ))
		{
			p = last_slash + 1;
			break;
		}
	}

	while( p < path + pathlen )
	{
		const char *end = p;
		size_t len;

		while( end < path + pathlen && *end != '/' )
			end++;
		len = (size_t)( end - p );

		if( len == 0 || ( len == 1 && p[0] == '.' ))
		{
			p = end + 1;
			continue;
		}

		if( !cur.is_dir || !ISO_FindInDir( &cur, p, len, &cur ))
			return false;

		if( cur.is_dir )
			ISO_DirCacheAdd( path, (size_t)( end - path ), &cur );

		p = end + 1;
	}

	*out = cur;
	return true;
}

static void ISO_FillStat( const iso_entry_t *ent, struct stat *st )
{
	memset( st, 0, sizeof( *st ));
	st->st_ino = ent->lba;
	st->st_size = ent->usize ? ent->usize : ent->size;
	st->st_mode = ent->is_dir ? ( S_IFDIR | 0555 ) : ( S_IFREG | 0444 );
	st->st_nlink = 1;
	st->st_blksize = ISO_SECTOR;
	st->st_blocks = ( ent->size + 511 ) / 512;
}

static int ISO_Open( struct _reent *r, void *fileStruct, const char *path, int flags, int mode )
{
	iso_file_t *f = (iso_file_t *)fileStruct;
	iso_entry_t ent;
	(void)mode;

	if(( flags & O_ACCMODE ) != O_RDONLY || ( flags & ( O_CREAT | O_TRUNC | O_APPEND )))
	{
		r->_errno = EROFS;
		return -1;
	}
	if( !ISO_Lookup( path, &ent ))
	{
		r->_errno = ENOENT;
		return -1;
	}
	if( ent.is_dir )
	{
		r->_errno = EISDIR;
		return -1;
	}

	f->lba = ent.lba;
	f->size = ent.size;
	f->usize = ent.usize;
	f->pos = 0;
	{
		// -gc_filelog (build tooling): the open order feeds mk_gc_iso.py --order, which
		// lays these files out contiguously so a level load streams instead of seeking
		extern int Sys_CheckParm( const char *parm );
		if( Sys_CheckParm( "-gc_filelog" )) // not cached: the args file is read after the first opens
			SYS_Report( "[GC-OPEN] %s\n", path );
	}
	return (int)f;
}

static int ISO_Close( struct _reent *r, void *fd )
{
	(void)r;
	(void)fd;
	return 0;
}

static qboolean GCZ_BE32At( const iso_file_t *f, u32 off, u32 *out )
{
	const u8 *buf = ISO_Sector( f->lba + off / ISO_SECTOR );
	off %= ISO_SECTOR;
	if( !buf || off + 4U > ISO_SECTOR ) // table entries are 8-aligned: never split
		return false;
	*out = ((u32)buf[off] << 24 ) | ((u32)buf[off + 1] << 16 ) | ((u32)buf[off + 2] << 8 ) | buf[off + 3];
	return true;
}

// decode chunk 'idx' of f (ulen bytes when whole) into dst
static qboolean GCZ_ReadChunk( const iso_file_t *f, u32 idx, u32 ulen, u8 *dst )
{
	u32 start, clen;
	size_t in_bytes, out_bytes;
	tinfl_status st;

	if( !GCZ_BE32At( f, 16U + idx * 8U, &start ) || !GCZ_BE32At( f, 20U + idx * 8U, &clen ) || clen > GCZ_CHUNK )
		return false;
	if( clen == ulen && ( clen % ISO_SECTOR ) == 0 ) // stored, whole sectors
		return iso_read( f->lba + start / ISO_SECTOR, clen / ISO_SECTOR, dst ) ? true : false;
	if( clen == ulen ) // stored tail shorter than its sectors
	{
		if( !iso_read( f->lba + start / ISO_SECTOR, ( clen + ISO_SECTOR - 1 ) / ISO_SECTOR, gcz_in ))
			return false;
		memcpy( dst, gcz_in, clen );
		return true;
	}
	if( !iso_read( f->lba + start / ISO_SECTOR, ( clen + ISO_SECTOR - 1 ) / ISO_SECTOR, gcz_in ))
		return false;
	tinfl_init( &gcz_inflator );
	in_bytes = clen;
	out_bytes = ulen;
	st = tinfl_decompress( &gcz_inflator, gcz_in, &in_bytes, dst, dst, &out_bytes, TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF );
	return st == TINFL_STATUS_DONE && out_bytes == ulen;
}

static ssize_t GCZ_Read( struct _reent *r, iso_file_t *f, char *ptr, size_t len )
{
	size_t done = 0;

	if( f->pos >= f->usize )
		return 0;
	if( len > f->usize - f->pos )
		len = f->usize - f->pos;

	while( done < len )
	{
		const u32 idx = f->pos / GCZ_CHUNK, off = f->pos % GCZ_CHUNK;
		const u32 ulen = ( f->usize - idx * GCZ_CHUNK < GCZ_CHUNK ) ? f->usize - idx * GCZ_CHUNK : GCZ_CHUNK;
		size_t chunk = ulen - off;

		if( chunk > len - done )
			chunk = len - done;

		if( off == 0 && chunk == ulen && !( gcz_out_lba == f->lba && gcz_out_chunk == idx ))
		{
			// whole chunk: straight into the caller's buffer
			if( !GCZ_ReadChunk( f, idx, ulen, (u8 *)ptr + done ))
				goto fail;
		}
		else
		{
			if( gcz_out_lba != f->lba || gcz_out_chunk != idx )
			{
				gcz_out_lba = 0xFFFFFFFFU;
				if( !GCZ_ReadChunk( f, idx, ulen, gcz_out ))
					goto fail;
				gcz_out_lba = f->lba;
				gcz_out_chunk = idx;
			}
			memcpy( ptr + done, gcz_out + off, chunk );
		}
		done += chunk;
		f->pos += (u32)chunk;
	}
	return (ssize_t)done;

fail:
	SYS_Report( "[GC] GCZ read failed (lba %u, pos %u)\n", (unsigned)f->lba, (unsigned)f->pos );
	r->_errno = EIO;
	return done ? (ssize_t)done : -1;
}

static ssize_t ISO_Read( struct _reent *r, void *fd, char *ptr, size_t len )
{
	iso_file_t *f = (iso_file_t *)fd;
	size_t done = 0;

	if( f->usize )
		return GCZ_Read( r, f, ptr, len );

	if( f->pos >= f->size )
		return 0;
	if( len > f->size - f->pos )
		len = f->size - f->pos;

	while( done < len )
	{
		u32 sec = f->lba + f->pos / ISO_SECTOR;
		u32 off = f->pos % ISO_SECTOR;
		size_t left = len - done;

		if( off == 0 && left >= ISO_SECTOR )
		{
			// whole sectors straight into the caller's buffer
			u32 count = (u32)( left / ISO_SECTOR );
			if( !iso_read( sec, count, ptr + done ))
			{
				r->_errno = EIO;
				return done ? (ssize_t)done : -1;
			}
			done += (size_t)count * ISO_SECTOR;
			f->pos += count * ISO_SECTOR;
		}
		else
		{
			const u8 *buf = ISO_Sector( sec );
			size_t chunk = ISO_SECTOR - off;

			if( !buf )
			{
				r->_errno = EIO;
				return done ? (ssize_t)done : -1;
			}
			if( chunk > left )
				chunk = left;
			memcpy( ptr + done, buf + off, chunk );
			done += chunk;
			f->pos += (u32)chunk;
		}
	}
	return (ssize_t)done;
}

static off_t ISO_Seek( struct _reent *r, void *fd, off_t pos, int dir )
{
	iso_file_t *f = (iso_file_t *)fd;
	off_t target;

	switch( dir )
	{
	case SEEK_SET: target = pos; break;
	case SEEK_CUR: target = (off_t)f->pos + pos; break;
	case SEEK_END: target = (off_t)( f->usize ? f->usize : f->size ) + pos; break;
	default:
		r->_errno = EINVAL;
		return -1;
	}
	if( target < 0 )
	{
		r->_errno = EINVAL;
		return -1;
	}
	f->pos = (u32)target;
	return target;
}

static int ISO_Fstat( struct _reent *r, void *fd, struct stat *st )
{
	iso_file_t *f = (iso_file_t *)fd;
	iso_entry_t ent = { f->lba, f->size, false, f->usize };
	(void)r;
	ISO_FillStat( &ent, st );
	return 0;
}

static int ISO_Stat( struct _reent *r, const char *path, struct stat *st )
{
	iso_entry_t ent;

	if( !ISO_Lookup( path, &ent ))
	{
		r->_errno = ENOENT;
		return -1;
	}
	ISO_FillStat( &ent, st );
	return 0;
}

static DIR_ITER *ISO_DirOpen( struct _reent *r, DIR_ITER *dirState, const char *path )
{
	iso_dir_t *d = (iso_dir_t *)dirState->dirStruct;
	iso_entry_t ent;

	if( !ISO_Lookup( path, &ent ))
	{
		r->_errno = ENOENT;
		return NULL;
	}
	if( !ent.is_dir )
	{
		r->_errno = ENOTDIR;
		return NULL;
	}
	d->lba = ent.lba;
	d->size = ent.size;
	d->offset = 0;
	return dirState;
}

static int ISO_DirReset( struct _reent *r, DIR_ITER *dirState )
{
	(void)r;
	((iso_dir_t *)dirState->dirStruct )->offset = 0;
	return 0;
}

static int ISO_DirNext( struct _reent *r, DIR_ITER *dirState, char *filename, struct stat *st )
{
	iso_dir_t *d = (iso_dir_t *)dirState->dirStruct;
	iso_entry_t ent;

	if( !ISO_NextRecord( d, &ent, filename, NAME_MAX + 1 ))
	{
		r->_errno = ENOENT;
		return -1; // end of directory
	}
	if( st )
		ISO_FillStat( &ent, st );
	return 0;
}

static int ISO_DirClose( struct _reent *r, DIR_ITER *dirState )
{
	(void)r;
	(void)dirState;
	return 0;
}

static const devoptab_t iso_devoptab = {
	.name = "dvd",
	.structSize = sizeof( iso_file_t ),
	.open_r = ISO_Open,
	.close_r = ISO_Close,
	.read_r = ISO_Read,
	.seek_r = ISO_Seek,
	.fstat_r = ISO_Fstat,
	.stat_r = ISO_Stat,
	.dirStateSize = sizeof( iso_dir_t ),
	.diropen_r = ISO_DirOpen,
	.dirreset_r = ISO_DirReset,
	.dirnext_r = ISO_DirNext,
	.dirclose_r = ISO_DirClose,
};

qboolean GC_ISO_Mount( gc_iso_read_fn reader )
{
	qboolean have_pvd = false;

	if( iso_mounted || !reader )
		return iso_mounted;

	iso_read = reader;
	iso_sec_lba = 0xFFFFFFFFU;
	iso_joliet = false;
	memset( iso_dircache, 0, sizeof( iso_dircache ));

	// walk the volume descriptor set; prefer a Joliet SVD (long names) over the PVD
	for( u32 lba = 16; lba < 32; lba++ )
	{
		const u8 *vd = ISO_Sector( lba );

		if( !vd || memcmp( vd + 1, "CD001", 5 ))
			break;
		if( vd[0] == 255 )
			break;

		if( vd[0] == 1 && !have_pvd )
		{
			iso_root.lba = ISO_LE32( vd + 156 + 2 );
			iso_root.size = ISO_LE32( vd + 156 + 10 );
			iso_root.is_dir = true;
			have_pvd = true;
		}
		else if( vd[0] == 2 && vd[88] == '%' && vd[89] == '/' && ( vd[90] == '@' || vd[90] == 'C' || vd[90] == 'E' ))
		{
			iso_root.lba = ISO_LE32( vd + 156 + 2 );
			iso_root.size = ISO_LE32( vd + 156 + 10 );
			iso_root.is_dir = true;
			iso_joliet = true;
			have_pvd = true;
			break;
		}
	}

	if( !have_pvd )
		return false;

	if( AddDevice( &iso_devoptab ) < 0 )
		return false;

	iso_mounted = true;
	SYS_Report( "[GC] dvd:/ mounted (%s, root lba %u)\n", iso_joliet ? "Joliet" : "ISO9660", (unsigned)iso_root.lba );
	return true;
}

void GC_ISO_Unmount( void )
{
	if( !iso_mounted )
		return;
	RemoveDevice( "dvd:" );
	iso_mounted = false;
}

#endif // XASH_GAMECUBE
