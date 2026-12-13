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
// fx_render.c -- what the scripts draw and play, with what the cgame has:
// sprites and models are entities, beams and rings are polys, a decal is a
// mark, a light goes through the wrapper that feeds the snow.

#include "cg_local.h"
#include "fx.h"
#include "fx_local.h"

// beams are camera facing as built here, so they turn with the main view only
#define FX_MAX_BEAM_PLANES  8       // a beam turned around itself
#define FX_MAX_RINGS        256     // rings along one line

// The two flags of ours never reach the engine. depthHack and wallhack are the
// trick of the player x-ray: the entity is drawn over the world, and only
// where the x-ray is allowed to.
static int FX_RenderFx(int renderfx)
{
	int flags;

	flags = renderfx & ~(FX_RF_CULLNEAR | FX_RF_DEPTHHACK);
	if ((renderfx & FX_RF_DEPTHHACK) && CG_BE_FEATURE_ENABLED(CG_BE_TEAM_FOE_WH))
	{
		flags |= RF_DEPTHHACK;
	}
	return flags;
}

static void FX_PolyVert(polyVert_t* vert, const vec3_t xyz, float s, float t, const fxColor_t color)
{
	VectorCopy(xyz, vert->xyz);
	vert->st[0] = s;
	vert->st[1] = t;
	memcpy(vert->modulate, color, sizeof(vert->modulate));
}

// a square with its lower left corner at origin, along left and up
static void FX_QuadStamp(const vec3_t origin, const vec3_t left, const vec3_t up,
                         qhandle_t shader, const fxColor_t color)
{
	polyVert_t* v;
	vec3_t      corner;

	v = CG_PolyBatchAlloc(shader, 4);

	VectorAdd(origin, left, corner);
	VectorAdd(corner, up, corner);
	FX_PolyVert(&v[0], corner, 0, 0, color);

	VectorSubtract(origin, left, corner);
	VectorAdd(corner, up, corner);
	FX_PolyVert(&v[1], corner, 1, 0, color);

	VectorSubtract(origin, left, corner);
	VectorSubtract(corner, up, corner);
	FX_PolyVert(&v[2], corner, 1, 1, color);

	VectorAdd(origin, left, corner);
	VectorSubtract(corner, up, corner);
	FX_PolyVert(&v[3], corner, 0, 1, color);

	fx.polys = qtrue;
}

// a band of the given half width from start to end, lying along up
static void FX_BeamQuad(const vec3_t start, const vec3_t end, const vec3_t up, float halfWidth,
                        qhandle_t shader, const fxColor_t color)
{
	polyVert_t* v;
	vec3_t      side;
	vec3_t      corner;

	v = CG_PolyBatchAlloc(shader, 4);

	VectorScale(up, halfWidth, side);

	VectorSubtract(start, side, corner);
	FX_PolyVert(&v[0], corner, 0, 0, color);
	VectorAdd(start, side, corner);
	FX_PolyVert(&v[1], corner, 0, 1, color);
	VectorAdd(end, side, corner);
	FX_PolyVert(&v[2], corner, 1, 1, color);
	VectorSubtract(end, side, corner);
	FX_PolyVert(&v[3], corner, 1, 0, color);

	fx.polys = qtrue;
}

// across a line from start to end, the way the eye sees it
static qboolean FX_LineUp(const vec3_t start, const vec3_t end, vec3_t up)
{
	vec3_t  v1;
	vec3_t  v2;

	VectorSubtract(start, cg.refdef.vieworg, v1);
	VectorNormalize(v1);
	VectorSubtract(end, cg.refdef.vieworg, v2);
	VectorNormalize(v2);
	CrossProduct(v1, v2, up);

	// zero when the line points straight at the eye
	return (VectorNormalize(up) != 0) ? qtrue : qfalse;
}

// across a direction, fixed to the world (MakeNormalVectors of q3mme)
static void FX_NormalVectors(const vec3_t dir, vec3_t right, vec3_t up)
{
	float d;

	// this turn guarantees a vector that is not along the direction
	VectorSet(right, dir[2], -dir[0], dir[1]);
	d = DotProduct(right, dir);
	VectorMA(right, -d, dir, right);
	VectorNormalize(right);
	CrossProduct(right, dir, up);
}

void FX_RenderSprite(fxRun_t* run, int renderfx)
{
	refEntity_t ent;

	if (run->size <= 0)
	{
		return;
	}
	if ((renderfx & FX_RF_CULLNEAR) && DistanceSquared(run->origin, cg.refdef.vieworg) < run->size * run->size)
	{
		// the eye is inside: only a blur would be seen
		return;
	}

	memset(&ent, 0, sizeof(ent));
	ent.reType = RT_SPRITE;
	ent.renderfx = FX_RenderFx(renderfx);
	VectorCopy(run->origin, ent.origin);
	VectorCopy(run->origin, ent.oldorigin);
	ent.customShader = run->shader;
	memcpy(ent.shaderRGBA, run->color, sizeof(ent.shaderRGBA));
	ent.radius = run->size;
	ent.rotation = run->rotate;
	ent.shaderTime = run->shaderTime * 0.001f;

	trap_R_AddRefEntityToScene(&ent);
}

// from the origin along dir, as wide as the size; a rotation turns further
// planes around the line, which makes the beam look the same from every side
void FX_RenderBeam(fxRun_t* run, int renderfx)
{
	vec3_t  start;
	vec3_t  end;
	vec3_t  direction;
	vec3_t  line;
	vec3_t  up;
	float   halfWidth;
	float   angle;
	int     planes;

	// drawn with polys: the flags of ours are for entities only
	(void)renderfx;

	VectorCopy(run->origin, start);
	VectorAdd(start, run->dir, end);
	VectorSubtract(end, start, direction);
	if (VectorNormalize(direction) == 0 || run->size <= 0)
	{
		return;
	}

	if (!FX_LineUp(start, end, line))
	{
		PerpendicularVector(line, direction);
	}
	VectorCopy(line, up);

	halfWidth = run->size * 0.5f;
	angle = 0;
	for (planes = 0; planes < FX_MAX_BEAM_PLANES; planes++)
	{
		FX_BeamQuad(start, end, up, halfWidth, run->shader, run->color);

		// no turn, or a turn that would never reach 180 degrees: one plane
		if (run->rotate <= 0)
		{
			break;
		}
		angle += run->rotate;
		if (angle > 180)
		{
			break;
		}
		RotatePointAroundVector(up, direction, line, angle);
	}
}

// a short streak along the velocity: as long as the size, as wide as the width
void FX_RenderSpark(fxRun_t* run, int renderfx)
{
	vec3_t  dir;
	vec3_t  start;
	vec3_t  end;
	vec3_t  direction;
	vec3_t  up;

	// drawn with polys: the flags of ours are for entities only
	(void)renderfx;

	if (run->size <= 0 || run->width <= 0)
	{
		return;
	}
	if (VectorNormalize2(run->velocity, dir) == 0)
	{
		return;
	}
	VectorMA(run->origin, -0.5f * run->size, dir, start);
	VectorMA(run->origin, 0.5f * run->size, dir, end);

	VectorCopy(dir, direction);
	if (!FX_LineUp(start, end, up))
	{
		PerpendicularVector(up, direction);
	}
	FX_BeamQuad(start, end, up, run->width * 0.5f, run->shader, run->color);
}

// squares along the line from the origin along dir, one every width
void FX_RenderRings(fxRun_t* run, int renderfx)
{
	vec3_t  start;
	vec3_t  end;
	vec3_t  dir;
	vec3_t  right;
	vec3_t  up;
	vec3_t  origin;
	float   length;
	float   stepSize;
	float   dist;
	int     rings;

	// drawn with polys: the flags of ours are for entities only
	(void)renderfx;

	VectorCopy(run->origin, start);
	VectorAdd(start, run->dir, end);
	VectorSubtract(end, start, dir);
	length = VectorNormalize(dir);
	if (length == 0 || run->size <= 0)
	{
		return;
	}

	stepSize = run->width;
	if (stepSize <= 1)
	{
		stepSize = 1;
	}
	FX_NormalVectors(dir, right, up);
	VectorScale(up, run->size, up);
	VectorScale(right, run->size, right);

	for (dist = 0, rings = 0; dist < length && rings < FX_MAX_RINGS; dist += stepSize, rings++)
	{
		VectorMA(start, dist, dir, origin);
		FX_QuadStamp(origin, right, up, run->shader, run->color);
	}
}

// a square in the plane of dir, turned by the roll
void FX_RenderQuad(fxRun_t* run, int renderfx)
{
	vec3_t  left;
	vec3_t  up;

	// drawn with polys: the flags of ours are for entities only
	(void)renderfx;

	if (run->size <= 0)
	{
		return;
	}

	PerpendicularVector(up, run->dir);
	RotatePointAroundVector(left, run->dir, up, run->angles[ROLL]);
	CrossProduct(run->dir, left, up);
	VectorScale(up, run->size, up);
	VectorScale(left, -run->size, left);

	FX_QuadStamp(run->origin, left, up, run->shader, run->color);
}

// a model: along dir, by its angles, or by the axis of the parent. The size scales it.
void FX_RenderModel(fxRun_t* run, int kind, int renderfx)
{
	refEntity_t ent;
	qboolean scale;
	int i;

	if (!run->model)
	{
		return;
	}

	memset(&ent, 0, sizeof(ent));
	VectorCopy(run->origin, ent.origin);
	VectorCopy(run->origin, ent.oldorigin);
	ent.hModel = run->model;
	ent.customShader = run->shader;
	ent.shaderTime = run->shaderTime * 0.001f;
	ent.renderfx = FX_RenderFx(renderfx);
	memcpy(ent.shaderRGBA, run->color, sizeof(ent.shaderRGBA));

	scale = qtrue;
	switch (kind)
	{
	case FX_MODEL_ANGLES:
		AnglesToAxis(run->angles, ent.axis);
		scale = (run->size > 0);
		break;

	case FX_MODEL_DIR:
		VectorCopy(run->dir, ent.axis[0]);
		RotateAroundDirection(ent.axis, run->rotate);
		break;

	default:
		AxisCopy(run->axis, ent.axis);
		break;
	}

	if (scale && run->size != 1.0f)
	{
		for (i = 0; i < 3; i++)
		{
			VectorScale(ent.axis[i], run->size, ent.axis[i]);
		}
		ent.nonNormalizedAxes = qtrue;
	}

	trap_R_AddRefEntityToScene(&ent);
}

// through the wrapper: it also tells the snow about the light
void FX_RenderLight(fxRun_t* run)
{
	CG_AddLightToScene(run->origin, run->size,
	                   run->color[0] * (1.0f / 255), run->color[1] * (1.0f / 255),
	                   run->color[2] * (1.0f / 255));
}

// a mark, as the impacts leave them; it fades with the other marks, the life of
// the script is not kept
void FX_RenderDecal(fxRun_t* run, int flags, int life)
{
	(void)life;

	if (run->size <= 0)
	{
		return;
	}

	CG_ImpactMark(run->shader, run->origin, run->dir, run->rotate,
	              run->color[0] * (1.0f / 255), run->color[1] * (1.0f / 255),
	              run->color[2] * (1.0f / 255), run->color[3] * (1.0f / 255),
	              (flags & DECAL_ALPHA) ? qtrue : qfalse, run->size,
	              (flags & DECAL_TEMP) ? qtrue : qfalse, qfalse);
}

// to the wall in front, 8000 units at most: the origin moves there and the
// dir becomes the normal of the wall
void FX_RenderTrace(fxRun_t* run)
{
	trace_t tr;
	vec3_t  end;

	VectorMA(run->origin, 8000, run->dir, end);
	trap_CM_BoxTrace(&tr, run->origin, end, vec3_origin, vec3_origin, 0, CONTENTS_SOLID);
	if (tr.fraction < 1)
	{
		VectorCopy(tr.endpos, run->origin);
		VectorCopy(tr.plane.normal, run->dir);
	}
}

void FX_PlaySound(fxRun_t* run, sfxHandle_t sfx)
{
	if (sfx > 0)
	{
		trap_S_StartSound(run->origin, ENTITYNUM_WORLD, CHAN_AUTO, sfx);
	}
}

// The sound belongs to an entity, the only way the engine knows one: it ends
// when that entity is not given the sound again. Without one there is silence.
void FX_PlayLoopSound(fxRun_t* run, sfxHandle_t sfx)
{
	int entityNum;

	entityNum = run->parent.entityNum;
	if (sfx > 0 && (run->parent.flags & FXP_ENTITYNUM)
	        && entityNum >= 0 && entityNum < MAX_GENTITIES)
	{
		trap_S_AddLoopingSound(entityNum, run->origin, run->velocity, sfx);
	}
}
