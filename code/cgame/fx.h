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
// fx.h -- the scripted effects (scripts/*.fx), ported from q3mme

#ifndef FX_H
#define FX_H

#include "fx_types.h"
#include "../game/bg_public.h"       // WP_NUM_WEAPONS and the rest of the weapon numbers

#ifdef __cplusplus
extern "C" {
#endif

// reads the script files and compiles the scripts; CG_Init
void FX_Init(void);

// the script of that name, 0 when there is none or it does not compile
fxHandle_t FX_Register(const char* name);

// the switch is on and the script is there: the cgame hooks ask this
qboolean FX_Active(fxHandle_t handle);

// Runs a script. parent says what the script starts with, key tells the
// particles of one player or missile apart from the others (a centity_t,
// a predicted missile, NULL when it does not matter).
void FX_Run(fxHandle_t handle, const fxParent_t* parent, const void* key);

// once a frame, in this order:
//   FX_FrameBegin  right after trap_R_ClearScene
//   FX_FrameRun    with the scene, after the view is known: what lives already is drawn
//   FX_FrameEnd    after the last hook of the frame: what was born this frame is drawn
void FX_FrameBegin(int time);
void FX_FrameRun(void);
void FX_FrameEnd(void);

// drops every particle; the demo was wound back, the map restarted
void FX_Reset(void);

// shakes the view for the vibrate command; origin and angles are the view's
void FX_VibrateView(float scale, vec3_t origin, vec3_t angles);

// console
void FX_List(void);
void FX_Reload(void);
void FX_Fire(const char* name);
// what became of the particles that trace since the last call, and the count starts over
void FX_Stats(void);

// ===== what the cgame hooks run =====

// a script for every weapon and occasion, 0 when the files have none
typedef struct
{
	fxHandle_t  flash;          // the light of the muzzle
	fxHandle_t  fire;           // the shot itself
	fxHandle_t  impact;         // what it does where it lands
	fxHandle_t  projectile;     // the missile in flight
	fxHandle_t  trail;          // what it leaves behind, or its beam
} fxWeaponScripts_t;

typedef struct
{
	fxHandle_t  bubbles;        // shots under water
	fxHandle_t  teleportIn;     // a player teleported in
	fxHandle_t  teleportOut;    // a player teleported out
	fxHandle_t  gibbed;         // a player blown to pieces
	fxHandle_t  haste;          // the trail of one with haste
	fxHandle_t  hitBlood;       // what a hit leaves on the skin of a body
	fxHandle_t  hitDrops;       // what drips out of the wound of a hit
	fxHandle_t  railBlood;      // the stream a rail knocks out of the far side of a body
} fxCommonScripts_t;

extern fxWeaponScripts_t fxWeapons[WP_NUM_WEAPONS];
extern fxCommonScripts_t fxCommon;

// once the files are read: the scripts by the names above
void FX_RegisterScripts(void);

// Every one of these tells whether the script was there and ran: then the
// caller leaves its own effect out.

// CG_MissileHitWall. The origin is put a hair in front of what was hit when a
// trace finds what was hit from the outside, as the server's points, told of
// to the unit, need. A lightning that misses arrives from the server without
// its weapon: it is taken for one here. What the script keeps from one call
// to the next (once, interval, distance) is kept for each place of its own.
qboolean FX_Impact(int weapon, int clientNum, const vec3_t origin, const vec3_t dir);

// the flash of a weapon where its tag_flash is; life is how long ago the shot was
qboolean FX_Flash(int weapon, const refEntity_t* flash, float life, const void* key);

#define FX_MISSILE_PROJECTILE  1   // the missile itself was drawn by its script
#define FX_MISSILE_TRAIL       2   // so was what it leaves behind
int FX_Missile(int weapon, const vec3_t origin, const vec3_t velocity, int spin, int entityNum, const void* key);

// A missile in flight says who fired it; the event of its hit on a player
// does not. So the one is remembered for the other.
void FX_MissileSeen(int entityNum, int clientNum);
int FX_MissileShooter(int entityNum);

// CG_Grapple: the rope from the one who shot it to the hook, and the hook
// itself. Tells what was drawn, as FX_Missile does.
int FX_Grapple(const centity_t* cent);

// CG_RailTrail: the beam between the two points, in the colors of the one who shot
qboolean FX_Rail(clientInfo_t* ci, const vec3_t start, const vec3_t end);

// CG_LightningBolt: the shaft from the muzzle to where the trace ended
qboolean FX_Lightning(const vec3_t start, const vec3_t end, const vec3_t color, const void* key);

// CG_BubbleTrail
qboolean FX_Bubbles(const vec3_t start, const vec3_t end, const void* key);

// EV_PLAYER_TELEPORT_IN, EV_PLAYER_TELEPORT_OUT: the effect at the place. The
// sound stays the cgame's own, the scripts play none.
qboolean FX_Teleport(qboolean in, const vec3_t origin);

// EV_GIB_PLAYER: the pieces are the script's. es is the state the event came
// on, frozen whether the body was frozen. The script is given the body, as
// the cgame knows it (GibsBurst): where it is and how fast it was going
// (origin, velocity), the blast that tore it apart (blast), where it faced
// (dir, angles) and how it stood (height, lying), whether it was frozen, and
// the color of its blood. A frozen body is given the color it is drawn in as
// frozen (cg_teamFrozenColor, cg_enemyFrozenColor), since no blood comes out
// of it. Which kind of pieces it makes by cg_newGibs is for the script to say.
qboolean FX_Gibbed(const vec3_t origin, const entityState_t* es, qboolean frozen, const void* key);

// CG_Bleed: what a hit of weapon left on the skin of a body at point, on a
// surface whose way out is dir. A frozen body is ice and bleeds not: frozen
// says so, and then the script alone says what the hit looks like. Otherwise
// color is the blood as the settings of the player ask for, and style which
// blood it is: 0 the mod's, 1 the old one, 2 the mod's without picmip, 3 the
// alternative one. The body of the one who looks is not to have it all over
// the view: width says when it is that body (1).
qboolean FX_HitBlood(const vec3_t point, const vec3_t dir, int weapon, int victim, qboolean frozen, int style);

// CG_GibsHitBlood: what drips out of the wound of a hit of weapon, at point.
// For which weapons it bleeds, and how much, is the script's.
void FX_HitDrops(const vec3_t point, int weapon);

// CG_GibsRailBlood: what a rail knocked out of the far side of a body, at
// out, along the beam (dir).
void FX_GibsRailBlood(const vec3_t out, const vec3_t dir);

// CG_GibsShockwave: throws the pieces a script marked as a piece of a body
// (gib) by the rule the cgame throws its own by. blast is where it went off,
// from a hair in front of it (the trace for a wall in between starts there),
// radius how far it reaches.
void FX_GibsKick(const vec3_t blast, const vec3_t from, float radius);

// CG_HasteTrail: the puffs behind one who runs with haste
qboolean FX_Haste(const vec3_t origin, const void* key);

#ifdef __cplusplus
}
#endif

#endif
