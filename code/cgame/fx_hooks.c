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
// fx_hooks.c -- the scripts by the names the cgame knows, and what each
// place of the cgame hands to them.

#include "cg_local.h"
#include "fx.h"
#include "fx_local.h"

fxWeaponScripts_t fxWeapons[WP_NUM_WEAPONS];
fxCommonScripts_t fxCommon;

// who fired a missile, by the number of its entity: 0 when that is not
// known, the client and 1 otherwise
static byte fxMissileOwner[MAX_GENTITIES];

// the name of a weapon in the scripts: weapon/<name>/...
static const char* FX_WeaponName(int weapon)
{
	switch (weapon)
	{
	case WP_GAUNTLET:
		return "gauntlet";
	case WP_MACHINEGUN:
		return "machinegun";
	case WP_SHOTGUN:
		return "shotgun";
	case WP_GRENADE_LAUNCHER:
		return "grenade";
	case WP_ROCKET_LAUNCHER:
		return "rocket";
	case WP_PLASMAGUN:
		return "plasma";
	case WP_RAILGUN:
		return "rail";
	case WP_LIGHTNING:
		return "lightning";
	case WP_BFG:
		return "bfg";
	case WP_GRAPPLING_HOOK:
		return "grapple";
	default:
		return NULL;
	}
}

void FX_RegisterScripts(void)
{
	int weapon;

	memset(fxWeapons, 0, sizeof(fxWeapons));
	memset(&fxCommon, 0, sizeof(fxCommon));

	for (weapon = 0; weapon < WP_NUM_WEAPONS; weapon++)
	{
		const char* name = FX_WeaponName(weapon);
		fxWeaponScripts_t* scripts = &fxWeapons[weapon];

		if (!name)
		{
			continue;
		}
		scripts->flash = FX_Register(va("weapon/%s/flash", name));
		scripts->fire = FX_Register(va("weapon/%s/fire", name));
		scripts->impact = FX_Register(va("weapon/%s/impact", name));
		scripts->projectile = FX_Register(va("weapon/%s/projectile", name));
		scripts->trail = FX_Register(va("weapon/%s/trail", name));
	}

	fxCommon.bubbles = FX_Register("weapon/common/bubbles");
	fxCommon.teleportIn = FX_Register("player/teleportIn");
	fxCommon.teleportOut = FX_Register("player/teleportOut");
	fxCommon.gibbed = FX_Register("player/gibbed");
	fxCommon.haste = FX_Register("player/haste");
	fxCommon.hitBlood = FX_Register("player/hitBlood");
	fxCommon.hitDrops = FX_Register("player/hitDrops");
	fxCommon.railBlood = FX_Register("player/railBlood");
}

// the color of the blood in the parent, as the settings of the player ask for
// it: by style, the one CG_Bleed goes by
static void FX_BloodColor(fxParent_t* parent, int style)
{
	vec4_t color;
	int i;

	if (style == 3)
	{
		// the alternative blood has a color of its own
		Vector4Copy(cg.beAltBloodColor, color);
	}
	else
	{
		CG_GetBloodColor(color);
	}
	for (i = 0; i < 4; i++)
	{
		parent->color[i] = (byte)(color[i] * 255);
	}
	parent->flags |= FXP_COLOR;
}

void FX_MissileSeen(int entityNum, int clientNum)
{
	if (entityNum >= 0 && entityNum < MAX_GENTITIES)
	{
		fxMissileOwner[entityNum] = (clientNum >= 0 && clientNum < MAX_CLIENTS) ? (byte)(clientNum + 1) : 0;
	}
}

int FX_MissileShooter(int entityNum)
{
	if (entityNum < 0 || entityNum >= MAX_GENTITIES || !fxMissileOwner[entityNum])
	{
		return -1;
	}
	return fxMissileOwner[entityNum] - 1;
}

// What a script keeps from one call to the next, as by an interval, is kept
// for each place of its own. Not for each shooter of its own: the event that
// tells of a lightning that misses says neither who fired nor with what, and
// what the local player fires is told of every frame by the prediction and
// by the server as well, which have only the place in common.
#define FX_IMPACT_KEYS       1024
#define FX_IMPACT_CELL       128.0f

static byte fxImpactKeys[FX_IMPACT_KEYS];

static void* FX_ImpactKey(const vec3_t origin)
{
	unsigned int x = (unsigned int)(int)floor(origin[0] / FX_IMPACT_CELL);
	unsigned int y = (unsigned int)(int)floor(origin[1] / FX_IMPACT_CELL);
	unsigned int z = (unsigned int)(int)floor(origin[2] / FX_IMPACT_CELL);

	return &fxImpactKeys[((x * 73856093u) ^ (y * 19349663u) ^ (z * 83492791u)) & (FX_IMPACT_KEYS - 1)];
}

// The impact of a weapon, where it hit: a hair in front of what was hit,
// whoever tells of it. The rail brings the colors of the one who shot it,
// and what that one carries. The shaft of the lightning comes here every
// frame that it is on a wall, so a script may do part of its work by intervals.
qboolean FX_Impact(int weapon, int clientNum, const vec3_t origin, const vec3_t dir)
{
	fxHandle_t impact;
	fxParent_t parent;
	qboolean noShooter;

	// A lightning that misses is told of by the server without its weapon and
	// without who fired. It is the only impact that is, and the built-in
	// effect draws it as a lightning too
	noShooter = (weapon == WP_NONE);
	if (noShooter)
	{
		weapon = WP_LIGHTNING;
	}

	if (weapon < 0 || weapon >= WP_NUM_WEAPONS)
	{
		return qfalse;
	}
	impact = fxWeapons[weapon].impact;
	if (!FX_Active(impact))
	{
		return qfalse;
	}

	memset(&parent, 0, sizeof(parent));
	VectorCopy(origin, parent.origin);
	VectorCopy(dir, parent.dir);
	parent.flags = FXP_ORIGIN | FXP_DIR;

	// The server tells of an impact to the unit, so the point may be on what
	// was hit or in it: a bullet into a floor is told of on the floor itself,
	// and sparks born there end as soon as they come back down to it. The
	// script gets the point as the client's own trace gives it: a hair in
	// front of what was hit.
	{
		trace_t trace;
		vec3_t from;
		vec3_t to;

		VectorMA(origin, 1.5f, dir, from);
		VectorMA(origin, -1.5f, dir, to);
		trap_CM_BoxTrace(&trace, from, to, vec3_origin, vec3_origin, 0, CONTENTS_SOLID);
		if (trace.fraction < 1.0f)
		{
			VectorCopy(trace.endpos, parent.origin);
		}
	}

	// what the one who shot carries: a script may make a quad shot look its own way
	if (!noShooter && clientNum >= 0 && clientNum < MAX_CLIENTS)
	{
		parent.powerups = cg_entities[clientNum].currentState.powerups;
		parent.flags |= FXP_POWERUPS;
	}

	if (weapon == WP_RAILGUN && clientNum >= 0 && clientNum < MAX_CLIENTS
	        && cgs.clientinfo[clientNum].infoValid)
	{
		const playerColors_t* colors = &cgs.clientinfo[clientNum].colors;
		int i;

		for (i = 0; i < 3; i++)
		{
			parent.color[i] = (byte)(colors->railCore[i] * 255);
			parent.color2[i] = (byte)(colors->railRings[i] * 255);
		}
		parent.color[3] = 255;
		parent.color2[3] = 255;
		parent.flags |= FXP_COLOR;
	}

	FX_Run(impact, &parent, FX_ImpactKey(parent.origin));
	return qtrue;
}

// The flash of a weapon where its tag_flash is, in the place of the flash
// model and of its light.
qboolean FX_Flash(int weapon, const refEntity_t* flash, float life, const void* key)
{
	fxHandle_t handle;
	fxParent_t parent;
	int i;

	if (weapon < 0 || weapon >= WP_NUM_WEAPONS)
	{
		return qfalse;
	}
	handle = fxWeapons[weapon].flash;
	if (!FX_Active(handle))
	{
		return qfalse;
	}

	memset(&parent, 0, sizeof(parent));
	VectorCopy(flash->origin, parent.origin);
	for (i = 0; i < 3; i++)
	{
		VectorCopy(flash->axis[i], parent.axis[i]);
	}
	VectorCopy(flash->axis[0], parent.dir);
	vectoangles(parent.dir, parent.angles);
	parent.life = life;
	parent.flags = FXP_ORIGIN | FXP_DIR | FXP_AXIS | FXP_ANGLES | FXP_LIFE;

	// the rail colors its flash like its beam
	if (flash->shaderRGBA[0] != 255 || flash->shaderRGBA[1] != 255 || flash->shaderRGBA[2] != 255)
	{
		for (i = 0; i < 4; i++)
		{
			parent.color[i] = flash->shaderRGBA[i];
		}
		parent.flags |= FXP_COLOR;
	}

	FX_Run(handle, &parent, key);
	return qtrue;
}

// A missile in flight: what it leaves behind, and the missile itself with
// its light and its sound. spin is how far it is turned around its line of
// flight. entityNum is the one the sound of its flight belongs to: the
// missiles the client predicts have none, and are silent.
int FX_Missile(int weapon, const vec3_t origin, const vec3_t velocity, int spin, int entityNum, const void* key)
{
	fxParent_t parent;
	fxHandle_t trail;
	fxHandle_t projectile;
	int drawn = 0;

	if (weapon < 0 || weapon >= WP_NUM_WEAPONS)
	{
		return 0;
	}
	trail = fxWeapons[weapon].trail;
	projectile = fxWeapons[weapon].projectile;
	if (!FX_Active(trail) && !FX_Active(projectile))
	{
		return 0;
	}

	memset(&parent, 0, sizeof(parent));
	VectorCopy(origin, parent.origin);
	VectorCopy(velocity, parent.velocity);
	parent.angles[ROLL] = (float)spin;
	if (VectorNormalize2(velocity, parent.dir) == 0)
	{
		parent.dir[2] = 1;
	}
	parent.flags = FXP_ORIGIN | FXP_VELOCITY | FXP_DIR | FXP_ANGLES;
	if (entityNum >= 0 && entityNum < MAX_GENTITIES)
	{
		parent.flags |= FXP_ENTITYNUM;
		parent.entityNum = entityNum;
	}

	if (FX_Active(trail))
	{
		FX_Run(trail, &parent, key);
		drawn |= FX_MISSILE_TRAIL;
	}
	if (FX_Active(projectile))
	{
		FX_Run(projectile, &parent, key);
		drawn |= FX_MISSILE_PROJECTILE;
	}
	return drawn;
}

// A grapple that sits where it landed: the rope from the gun of the one who
// shot it to the hook, and the hook itself, looking back along the rope.
int FX_Grapple(const centity_t* cent)
{
	const entityState_t* s1 = &cent->currentState;
	const centity_t* other;
	fxHandle_t trail = fxWeapons[WP_GRAPPLING_HOOK].trail;
	fxHandle_t projectile = fxWeapons[WP_GRAPPLING_HOOK].projectile;
	fxParent_t parent;
	vec3_t forward;
	vec3_t up;
	int drawn = 0;

	if (!FX_Active(trail) && !FX_Active(projectile))
	{
		return 0;
	}
	if (s1->otherEntityNum < 0 || s1->otherEntityNum >= MAX_GENTITIES)
	{
		return 0;
	}
	other = &cg_entities[s1->otherEntityNum];

	memset(&parent, 0, sizeof(parent));
	VectorCopy(cent->lerpOrigin, parent.origin);
	// from the hook to where the built-in rope begins
	VectorCopy(other->lerpOrigin, parent.dir);
	parent.dir[2] += 26;
	AngleVectors(other->lerpAngles, forward, NULL, up);
	VectorMA(parent.dir, -6, up, parent.dir);
	VectorSubtract(parent.dir, parent.origin, parent.dir);
	parent.flags = FXP_ORIGIN | FXP_DIR;

	if (FX_Active(trail))
	{
		FX_Run(trail, &parent, cent);
		drawn |= FX_MISSILE_TRAIL;
	}
	if (FX_Active(projectile))
	{
		// turned as the built-in hook is, and looking back along its rope
		VectorNormalize(parent.dir);
		VectorScale(parent.dir, -1, parent.dir);
		parent.angles[ROLL] = (float)s1->time;
		parent.flags |= FXP_ANGLES;
		FX_Run(projectile, &parent, cent);
		drawn |= FX_MISSILE_PROJECTILE;
	}
	return drawn;
}

// The beam of a rail between the two points, in the colors of the one who
// shot it.
qboolean FX_Rail(clientInfo_t* ci, const vec3_t start, const vec3_t end)
{
	fxHandle_t trail = fxWeapons[WP_RAILGUN].trail;
	fxParent_t parent;

	if (!FX_Active(trail))
	{
		return qfalse;
	}

	memset(&parent, 0, sizeof(parent));
	// as the built-in beam: the rail leaves the gun a little lower
	VectorCopy(start, parent.origin);
	parent.origin[2] -= 4;
	VectorSubtract(end, parent.origin, parent.dir);
	parent.flags = FXP_ORIGIN | FXP_DIR;

	if (ci)
	{
		int i;

		for (i = 0; i < 3; i++)
		{
			parent.color[i] = (byte)(ci->colors.railCore[i] * 255);
			parent.color2[i] = (byte)(ci->colors.railRings[i] * 255);
		}
		parent.color[3] = 255;
		parent.color2[3] = 255;
		parent.flags |= FXP_COLOR;
	}

	FX_Run(trail, &parent, NULL);
	return qtrue;
}

// The shaft of a lightning gun from the muzzle to where the trace ended.
qboolean FX_Lightning(const vec3_t start, const vec3_t end, const vec3_t color, const void* key)
{
	fxHandle_t trail = fxWeapons[WP_LIGHTNING].trail;
	fxParent_t parent;
	int i;

	if (!FX_Active(trail))
	{
		return qfalse;
	}

	memset(&parent, 0, sizeof(parent));
	VectorCopy(start, parent.origin);
	VectorSubtract(end, start, parent.dir);
	for (i = 0; i < 3; i++)
	{
		parent.color[i] = (byte)(color[i] * 255);
	}
	parent.color[3] = 255;
	parent.flags = FXP_ORIGIN | FXP_DIR | FXP_COLOR;

	FX_Run(trail, &parent, key);
	return qtrue;
}

// Shots under water: the script decides where the bubbles go. It is run
// where the shot is in the water, and once more where it leaves or enters it.
qboolean FX_Bubbles(const vec3_t start, const vec3_t end, const void* key)
{
	fxHandle_t bubbles = fxCommon.bubbles;
	fxParent_t parent;
	int startContents;
	int endContents;

	if (!FX_Active(bubbles))
	{
		return qfalse;
	}

	memset(&parent, 0, sizeof(parent));
	parent.flags = FXP_ORIGIN;

	startContents = trap_CM_PointContents(start, 0);
	if (startContents & CONTENTS_WATER)
	{
		VectorCopy(start, parent.origin);
		FX_Run(bubbles, &parent, key);
	}
	endContents = trap_CM_PointContents(end, 0);
	if (endContents & CONTENTS_WATER)
	{
		VectorCopy(end, parent.origin);
		FX_Run(bubbles, &parent, key);
	}

	// only one end of it is in the water: the edge of the water is the other point
	if ((startContents ^ endContents) & CONTENTS_WATER)
	{
		trace_t trace;

		if (startContents & CONTENTS_WATER)
		{
			trap_CM_BoxTrace(&trace, end, start, vec3_origin, vec3_origin, 0, CONTENTS_WATER);
		}
		else
		{
			trap_CM_BoxTrace(&trace, start, end, vec3_origin, vec3_origin, 0, CONTENTS_WATER);
		}
		VectorCopy(trace.endpos, parent.origin);
		FX_Run(bubbles, &parent, key);
	}

	return qtrue;
}

// A player teleported: the effect at the place, a little low as the built-in
// one. in tells whether the player arrived or left.
qboolean FX_Teleport(qboolean in, const vec3_t origin)
{
	fxHandle_t handle = in ? fxCommon.teleportIn : fxCommon.teleportOut;
	fxParent_t parent;

	if (!FX_Active(handle))
	{
		return qfalse;
	}

	memset(&parent, 0, sizeof(parent));
	VectorCopy(origin, parent.origin);
	parent.origin[2] -= 24;
	parent.flags = FXP_ORIGIN;

	FX_Run(handle, &parent, NULL);
	return qtrue;
}

// A player blown to pieces: the pieces are the script's. What the body was,
// and what tore it, is for the cgame to know (GibsBurst), as it is for the
// pieces it makes itself: the script gets the facts and decides what to make
// of them. With gibs or blood off there is nothing to make, and the script
// is not run: the caller goes on to its own then, which makes none either.
qboolean FX_Gibbed(const vec3_t origin, const entityState_t* es, qboolean frozen, const void* key)
{
	fxParent_t parent;
	gibsBurst_t burst;
	vec3_t body;
	int i;

	if (!FX_Active(fxCommon.gibbed))
	{
		return qfalse;
	}
	VectorCopy(origin, body);
	if (!GibsBurst(body, es, frozen, &burst))
	{
		return qfalse;
	}

	memset(&parent, 0, sizeof(parent));
	VectorCopy(burst.origin, parent.origin);
	VectorCopy(burst.speed, parent.velocity);
	VectorCopy(burst.push, parent.blast);
	// the body: where it looked, how it stood
	VectorCopy(burst.forward, parent.dir);
	VectorSet(parent.angles, 0.0f, burst.yaw, 0.0f);
	parent.height = burst.height;
	parent.lying = burst.lying;
	parent.frozen = frozen ? 1.0f : 0.0f;
	if (frozen)
	{
		// no blood comes out of ice: the color is the one the body is drawn in
		// as frozen, by the settings for its team or for enemies. Whose body it
		// was is not always to be known: then the color of an enemy
		const float* frozen;

		frozen = (burst.frozenClient >= 0) ? cgs.clientinfo[burst.frozenClient].colors.frozen
		                                   : cgs.osp.enemyColors.frozen;
		for (i = 0; i < 3; i++)
		{
			parent.color[i] = (byte)(frozen[i] * 255);
		}
		parent.color[3] = 255;
		parent.flags |= FXP_COLOR;
	}
	else
	{
		FX_BloodColor(&parent, 0);
	}
	parent.flags |= FXP_ORIGIN | FXP_VELOCITY | FXP_DIR | FXP_ANGLES | FXP_BLAST | FXP_STANCE | FXP_FROZEN;

	FX_Run(fxCommon.gibbed, &parent, key);
	return qtrue;
}

// What a hit left on the skin of a body: where it is, the way out of the body
// there, the weapon, whether the body was frozen, and the color of the blood.
// The script says what it looks like; the cgame only draws its own spot when
// there is no script.
qboolean FX_HitBlood(const vec3_t point, const vec3_t dir, int weapon, int victim, qboolean frozen, int style)
{
	fxParent_t parent;

	if (!FX_Active(fxCommon.hitBlood))
	{
		return qfalse;
	}

	memset(&parent, 0, sizeof(parent));
	VectorCopy(point, parent.origin);
	VectorCopy(dir, parent.dir);
	parent.weapon = (float)weapon;
	parent.frozen = frozen ? 1.0f : 0.0f;
	// which blood the settings of the player ask for
	parent.size = (float)style;
	// the body of the one who looks
	parent.width = (cg.snap && victim == cg.snap->ps.clientNum) ? 1.0f : 0.0f;
	if (!frozen)
	{
		FX_BloodColor(&parent, style);
	}
	parent.flags |= FXP_ORIGIN | FXP_DIR | FXP_WEAPON | FXP_SIZE | FXP_WIDTH | FXP_FROZEN;

	FX_Run(fxCommon.hitBlood, &parent, NULL);
	return qtrue;
}

// What drips out of the wound of a hit: where the wound is, the weapon the hit
// came from, and the color of the blood. For which weapons it bleeds, and how
// much, is the script's.
void FX_HitDrops(const vec3_t point, int weapon)
{
	fxParent_t parent;

	if (!FX_Active(fxCommon.hitDrops))
	{
		return;
	}

	memset(&parent, 0, sizeof(parent));
	VectorCopy(point, parent.origin);
	parent.weapon = (float)weapon;
	FX_BloodColor(&parent, 0);
	parent.flags |= FXP_ORIGIN | FXP_WEAPON | FXP_COLOR;

	FX_Run(fxCommon.hitDrops, &parent, NULL);
}

// What a rail knocked out of the far side of a body: where it comes out, and
// along which way (dir). The hit where the rail went in is the cgame's own.
void FX_GibsRailBlood(const vec3_t out, const vec3_t dir)
{
	fxParent_t parent;

	if (!FX_Active(fxCommon.railBlood))
	{
		return;
	}

	memset(&parent, 0, sizeof(parent));
	VectorCopy(out, parent.origin);
	VectorCopy(dir, parent.dir);
	FX_BloodColor(&parent, 0);
	parent.flags |= FXP_ORIGIN | FXP_DIR | FXP_COLOR;

	FX_Run(fxCommon.railBlood, &parent, NULL);
}

// The puffs behind one who runs with haste.
qboolean FX_Haste(const vec3_t origin, const void* key)
{
	fxParent_t parent;

	if (!FX_Active(fxCommon.haste))
	{
		return qfalse;
	}

	memset(&parent, 0, sizeof(parent));
	VectorCopy(origin, parent.origin);
	parent.origin[2] -= 16;
	parent.flags = FXP_ORIGIN;

	FX_Run(fxCommon.haste, &parent, key);
	return qtrue;
}
