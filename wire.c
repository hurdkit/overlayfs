/* wire.c - Parser for dir_readdir reply buffers.

   Copyright (C) 2026 Free Software Foundation, Inc.

   This file is part of the GNU Hurd.

   The GNU Hurd is free software; you can redistribute it and/or modify it
   under the terms of the GNU General Public License as published by
   the Free Software Foundation; either version 2, or (at your option)
   any later version.

   The GNU Hurd is distributed in the hope that it will be useful, but
   WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
   General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111, USA. */

#include "layer.h"

#include <string.h>

/* A struct dirent on the wire: d_ino (8 bytes), d_reclen (2), d_type
   (1), d_namlen (1), then the name and a NUL.  Fields are copied out
   because a layer chooses the alignment of its records.  */
#define WIRE_HEADER 12

bool
wire_component_ok (const char *name)
{
  return name[0] != '\0' && strcmp (name, ".") != 0
    && strcmp (name, "..") != 0 && !strchr (name, '/');
}

error_t
wire_dirent_next (const void *buf, size_t len, size_t *pos,
		  struct layer_dirent *ent)
{
  const unsigned char *p = (const unsigned char *) buf + *pos;
  uint64_t ino;
  uint16_t reclen;

  if (*pos >= len)
    return ENOENT;
  if (len - *pos < WIRE_HEADER)
    return EIO;

  memcpy (&ino, p, sizeof ino);
  memcpy (&reclen, p + 8, sizeof reclen);
  uint8_t namlen = p[11];

  if (reclen > len - *pos
      || reclen % 4 != 0
      || reclen < WIRE_HEADER + (size_t) namlen + 1
      || namlen == 0)
    return EIO;

  const char *name = (const char *) p + WIRE_HEADER;
  if (name[namlen] != '\0'
      || memchr (name, '\0', namlen)
      || memchr (name, '/', namlen))
    return EIO;

  ent->name = name;
  ent->namlen = namlen;
  ent->real_ino = ino;
  ent->d_type = p[10];
  *pos += reclen;
  return 0;
}
