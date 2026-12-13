/*
===========================================================================
Copyright (C) 2006 Sjoerd van der Berg ( harekiet @ gmail.com )

This file is part of Quake III Arena source code.

Quake III Arena source code is free software; you can redistribute it
and/or modify it under the terms of the GNU General Public License as
published by the Free Software Foundation; either version 2 of the License,
or (at your option) any later version.

Quake III Arena source code is distributed in the hope that it will be
useful, but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with Quake III Arena source code; if not, write to the Free Software
Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
===========================================================================
*/
// fx_types.h -- what the cgame hands to an FX script

#ifndef FX_TYPES_H
#define FX_TYPES_H

#include "../qcommon/q_shared.h"

#ifdef __cplusplus
extern "C" {
#endif

// a script, 0 when there is none
typedef int fxHandle_t;

// bits of fxParent_t.flags: what the caller has filled in
#define FXP_ORIGIN      0x0001
#define FXP_VELOCITY    0x0002
#define FXP_DIR         0x0004
#define FXP_ANGLES      0x0008
#define FXP_SIZE        0x0010
#define FXP_WIDTH       0x0020
#define FXP_COLOR       0x0040
#define FXP_SHADER      0x0080
#define FXP_MODEL       0x0100
#define FXP_AXIS        0x0200
#define FXP_LIFE        0x0400
// the entity a loopSound of the script belongs to
#define FXP_ENTITYNUM   0x0800
// what the one who caused it carries: a bit per powerup, as the state of a player has it
#define FXP_POWERUPS    0x1000
// the push of the blast that tore a body apart, in u/s
#define FXP_BLAST       0x2000
// the body torn apart was frozen
#define FXP_FROZEN      0x4000
// the weapon a hit was made with: its number
#define FXP_WEAPON      0x8000
// how the body stood: how tall, and whether it lies
#define FXP_STANCE      0x10000

typedef byte fxColor_t[4];

// the script starts with these values, see the fxScript.txt of q3mme
typedef struct
{
	int         flags;
	vec3_t      origin;
	vec3_t      velocity;
	vec3_t      dir;
	fxColor_t   color;
	qhandle_t   shader;
	float       life;
	float       size;
	float       width;
	qhandle_t   model;
	vec3_t      angles;
	vec3_t      axis[3];
	fxColor_t   color2;
	int         entityNum;
	int         powerups;
	// numbers the math reads: so they are floats, all of them
	vec3_t      blast;      // the push of the blast that tore a body apart, 0 without one
	float       height;     // of the body a script is to take apart: how tall it stands
	float       lying;      // -1 for a body on its back, 1 on its face, 0 when it does not lie
	float       frozen;     // 1 when the body torn apart was frozen
	float       weapon;     // the number of the weapon a hit was made with
} fxParent_t;

#ifdef __cplusplus
}
#endif

#endif
