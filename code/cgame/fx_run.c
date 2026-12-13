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
// fx_run.c -- runs the scripts: the particle arena, the interpreter, the frame
// Ported from the client/fx_main.c of q3mme.

#include "cg_local.h"
#include "fx.h"
#include "fx_local.h"

fxMain_t fx;

// particles and per-key state live here: one block of memory, a header in
// front of every part of it
static union
{
	void*       align;
	fxWord_t    words[FX_ARENA_WORDS];
} fxArena;

// the cvars the scripts read by name
static fxCvar_t fxCvars[FX_MAX_CVARS];
static int fxCvarCount;

static void FX_RunCode(fxRun_t* run, const fxWord_t* data);

// ===== small things =====

// Every offset the scripts carry is from the start of the run, to one of its
// floats. With FX_VECTOR_PARENT it is one of the parent's, inside the run too.
static const float* FX_FloatSrc(const fxRun_t* run, int offset)
{
	return (const float*)((const char*)run + (offset & ~FX_VECTOR_PARENT));
}

static float* FX_FloatDst(const fxRun_t* run, int offset)
{
	return (float*)((char*)run + offset);
}

static float FX_WordFloat(const fxWord_t* word)
{
	float       value;

	memcpy(&value, word, sizeof(value));
	return value;
}

// 0 to count - 1 from a value that runs from 0 to 1
static int FX_ListIndex(float value, int count)
{
	int         index;

	index = (int)value;
	if (index < 0)
	{
		index = 0;
	}
	if (index >= count)
	{
		index = count - 1;
	}
	return index;
}

// a pointer, as a key: its low bits tell the particles of one player from
// those of another, 32 bits are enough for that
static unsigned int FX_Key(const void* address)
{
	return (unsigned int)(intptr_t)address;
}

static qboolean FX_Enabled(void)
{
	return (cg_fx.integer && CG_BE_FEATURE_ENABLED(CG_BE_FX)) ? qtrue : qfalse;
}

void QDECL FX_Warn(const char* fmt, ...)
{
	va_list     argptr;
	char        text[256];

	fx.warned++;

	// one line a second is enough for a script that goes wrong every frame
	if (fx.warnedAt && fx.time - fx.warnedAt < 1000 && fx.time >= fx.warnedAt)
	{
		return;
	}
	// 1, not 0: 0 means that there was no warning yet
	fx.warnedAt = (fx.time != 0) ? fx.time : 1;

	va_start(argptr, fmt);
	vsnprintf(text, sizeof(text), fmt, argptr);
	va_end(argptr);

	CG_Printf(S_COLOR_YELLOW "fx: %s\n", text);
}

int FX_Rand(void)
{
	fx.seed = (int)(((unsigned int)fx.seed * 69069u) + 1u);
	return fx.seed;
}

float FX_Random(void)
{
	return (float)(FX_Rand() & 0xffff) * (1.0f / 0x10000);
}

// ===== the cvars =====

int FX_CvarRef(const char* name)
{
	int     i;

	for (i = 0; i < fxCvarCount; i++)
	{
		if (!Q_stricmp(fxCvars[i].name, name))
		{
			return i;
		}
	}

	if (fxCvarCount >= FX_MAX_CVARS || strlen(name) >= FX_MAX_CVAR_NAME)
	{
		return -1;
	}

	Q_strncpyz(fxCvars[fxCvarCount].name, name, FX_MAX_CVAR_NAME);
	return fxCvarCount++;
}

void FX_CvarReset(void)
{
	memset(fxCvars, 0, sizeof(fxCvars));
	fxCvarCount = 0;
}

// once a frame: the scripts read them many times
static void FX_CvarUpdate(void)
{
	char    buffer[32];
	int     i;

	for (i = 0; i < fxCvarCount; i++)
	{
		trap_Cvar_VariableStringBuffer(fxCvars[i].name, buffer, sizeof(buffer));
		fxCvars[i].value = (float)atof(buffer);
	}
}

// ===== math =====

static float FX_MathEval(fxRun_t* run, const fxWord_t** data, int depth)
{
	float   a;
	float   b;
	int     op;

	if (depth > FX_MAX_MATH_DEPTH)
	{
		FX_Warn("an expression is nested too deep");
		fx.stop = qtrue;
		return 0.0f;
	}

	op = *(*data)++;
	switch (op)
	{
	case FXM_CONST:
		return FX_WordFloat((*data)++);

	case FXM_VAR:
		return *FX_FloatDst(run, *(*data)++);

	case FXM_VECLEN:
		return VectorLength(FX_FloatSrc(run, *(*data)++));

	case FXM_PARENT:
		return *(const float*)((const char*)run + *(*data)++);

	case FXM_POWERUP:
		return (run->parent.powerups & (1 << *(*data)++)) ? 1.0f : 0.0f;

	case FXM_CVAR:
		if (*(*data) < 0 || *(*data) >= fxCvarCount)
		{
			(*data)++;
			return 0.0f;
		}
		return fxCvars[*(*data)++].value;

	case FXM_NEG:
		return -FX_MathEval(run, data, depth + 1);

	case FXM_ADD:
		a = FX_MathEval(run, data, depth + 1);
		b = FX_MathEval(run, data, depth + 1);
		return a + b;

	case FXM_SUB:
		a = FX_MathEval(run, data, depth + 1);
		b = FX_MathEval(run, data, depth + 1);
		return a - b;

	case FXM_MUL:
		a = FX_MathEval(run, data, depth + 1);
		b = FX_MathEval(run, data, depth + 1);
		return a * b;

	case FXM_DIV:
		a = FX_MathEval(run, data, depth + 1);
		b = FX_MathEval(run, data, depth + 1);
		return a / b;

	case FXM_TEQ:
		a = FX_MathEval(run, data, depth + 1);
		b = FX_MathEval(run, data, depth + 1);
		return (a == b) ? 1.0f : 0.0f;

	case FXM_TNE:
		a = FX_MathEval(run, data, depth + 1);
		b = FX_MathEval(run, data, depth + 1);
		return (a != b) ? 1.0f : 0.0f;

	case FXM_LT:
		a = FX_MathEval(run, data, depth + 1);
		b = FX_MathEval(run, data, depth + 1);
		return (a < b) ? 1.0f : 0.0f;

	case FXM_LE:
		a = FX_MathEval(run, data, depth + 1);
		b = FX_MathEval(run, data, depth + 1);
		return (a <= b) ? 1.0f : 0.0f;

	case FXM_GT:
		a = FX_MathEval(run, data, depth + 1);
		b = FX_MathEval(run, data, depth + 1);
		return (a > b) ? 1.0f : 0.0f;

	case FXM_GE:
		a = FX_MathEval(run, data, depth + 1);
		b = FX_MathEval(run, data, depth + 1);
		return (a >= b) ? 1.0f : 0.0f;

	case FXM_AND:
		a = FX_MathEval(run, data, depth + 1);
		b = FX_MathEval(run, data, depth + 1);
		return (a != 0.0f && b != 0.0f) ? 1.0f : 0.0f;

	case FXM_OR:
		a = FX_MathEval(run, data, depth + 1);
		b = FX_MathEval(run, data, depth + 1);
		return (a != 0.0f || b != 0.0f) ? 1.0f : 0.0f;

	case FXM_SIN:
		return (float)sin(DEG2RAD(FX_MathEval(run, data, depth + 1)));

	case FXM_COS:
		return (float)cos(DEG2RAD(FX_MathEval(run, data, depth + 1)));

	case FXM_WAVE:
		return (float)sin(FX_MathEval(run, data, depth + 1) * 2 * M_PI);

	case FXM_SQRT:
		return (float)sqrt(FX_MathEval(run, data, depth + 1));

	case FXM_CEIL:
		return (float)ceil(FX_MathEval(run, data, depth + 1));

	case FXM_FLOOR:
		return (float)floor(FX_MathEval(run, data, depth + 1));

	case FXM_CLIP:
		a = FX_MathEval(run, data, depth + 1);
		if (a < 0.0f)
		{
			return 0.0f;
		}
		if (a > 1.0f)
		{
			return 1.0f;
		}
		return a;

	case FXM_PI:
		return M_PI;

	case FXM_RED:
		return run->color[0] * (1.0f / 255);

	case FXM_GREEN:
		return run->color[1] * (1.0f / 255);

	case FXM_BLUE:
		return run->color[2] * (1.0f / 255);

	case FXM_ALPHA:
		return run->color[3] * (1.0f / 255);

	case FXM_TIME:
		return fx.time * 0.001f;

	case FXM_RAND:
		fx.seed = (int)(((unsigned int)fx.seed * 16091u) + 1u);
		return (float)(fx.seed & 0xffff) * (1.0f / 0x10000);

	case FXM_CRAND:
		fx.seed = (int)(((unsigned int)fx.seed * 16091u) + 1u);
		return 1.0f - (2.0f / 0x10000) * (float)(fx.seed & 0xffff);

	default:
		FX_Warn("unknown math piece %d", op);
		fx.stop = qtrue;
		return 0.0f;
	}
}

const fxWord_t* FX_RunMath(fxRun_t* run, const fxWord_t* data, float* value)
{
	*value = FX_MathEval(run, &data, 0);
	return data;
}

// ===== the arena =====

// The size in front of a block is positive while it is free and negative
// while it is in use. The last word of the arena is zero.
static int FX_Needed(int size)
{
	return (size + (int)sizeof(fxWord_t) + FX_ALIGN - 1) & ~(FX_ALIGN - 1);
}

void* FX_Alloc(int size)
{
	fxWord_t*   search;
	fxWord_t*   start;
	int         needed;

	search = fx.allocSearch;
	start = search;
	needed = FX_Needed(size);

	while (1)
	{
		if (search[0] > needed)
		{
			// a larger free block: what is left stays free
			fxWord_t* rest = (fxWord_t*)((char*)search + needed);

			rest[0] = search[0] - needed;
			search[0] = needed;
			fx.allocSearch = rest;
		}
		else if (search[0] != needed)
		{
			if (search[0] < 0)
			{
				// in use: over it
				search = (fxWord_t*)((char*)search - search[0]);
			}
			else if (!search[0])
			{
				// the end of the arena: back to its start
				search = fxArena.words;
			}
			else
			{
				// free but too small: join it with a free block that follows
				fxWord_t* next = (fxWord_t*)((char*)search + search[0]);

				if (next[0] > 0)
				{
					search[0] += next[0];
					// the whole arena was seen when the block that follows is where we began
					if (next != start || search[0] >= needed)
					{
						continue;
					}
				}
				else
				{
					search = next;
					if (search != start)
					{
						continue;
					}
				}
			}
			// back where we began without finding anything
			if (search == start)
			{
				break;
			}
			continue;
		}

		search[0] = -needed;
		fx.allocSearch = (fxWord_t*)((char*)search + needed);
		return search + 1;
	}

	FX_Warn("out of particle memory for %d bytes", size);
	return NULL;
}

int FX_BlockSize(const void* block)
{
	return ((const fxWord_t*)block)[-1];
}

void FX_Free(void* block)
{
	fxWord_t*   head;
	fxWord_t*   next;

	if (!block)
	{
		return;
	}

	head = (fxWord_t*)block - 1;
	head[0] = -head[0];

	// one free block with a free block that follows
	next = (fxWord_t*)((char*)head + head[0]);
	if (next[0] > 0)
	{
		head[0] += next[0];
	}
}

// a particle is gone, and is not one of those alive any more
static void FX_EntityFree(fxEntity_t* entity)
{
	fx.entityLive--;
	FX_Free(entity);
}

// state a command keeps from frame to frame, found by its two keys
int* FX_GetActive(unsigned int key1, unsigned int key2, int size)
{
	fxActive_t* active;
	fxActive_t** list;
	unsigned int index;

	index = ((key1 ^ key2) >> FX_ACTIVE_HASH_SHIFT) ^ key1 ^ key2;
	index &= FX_ACTIVE_HASH_MASK;
	list = &fx.activeHash[index];

	while (list[0])
	{
		if (list[0]->key1 == key1 && list[0]->key2 == key2)
		{
			fx.last.activeCount++;
			fx.last.activeSize += FX_BlockSize(list[0]);
			list[0]->beenUsed = qtrue;
			return (int*)(list[0] + 1);
		}
		list = &list[0]->next;
	}

	active = FX_Alloc(sizeof(fxActive_t) + size);
	if (!active)
	{
		return NULL;
	}
	active->next = fx.activeHash[index];
	fx.activeHash[index] = active;
	active->key1 = key1;
	active->key2 = key2;
	active->until = 0;
	active->idle = qfalse;
	memset(active + 1, 0, size);
	active->beenUsed = qtrue;
	fx.last.activeCount++;
	fx.last.activeSize += FX_BlockSize(active);
	return (int*)(active + 1);
}

// ===== what a script hands to its particles =====

// A mask is a list of runs in four byte words, from the first variable on:
// skip, copy, skip, copy, and so on, closed by a zero.
static void FX_MaskInput(const int* mask, const void* readState, void* writeState)
{
	const fxWord_t* read = (const fxWord_t*)readState;
	fxWord_t* write = (fxWord_t*)writeState;

	// the run has all of its variables, the particle only what it reads
	read += mask[0];
	mask++;
	while (1)
	{
		int count;

		if (!mask[0])
		{
			break;
		}
		count = mask[0];
		while (count-- > 0)
		{
			*write++ = *read++;
		}
		if (!mask[1])
		{
			break;
		}
		read += mask[1];
		mask += 2;
	}
}

static void FX_MaskOutput(const int* mask, const void* readState, void* writeState)
{
	const fxWord_t* read = (const fxWord_t*)readState;
	fxWord_t* write = (fxWord_t*)writeState;

	write += mask[0];
	mask++;
	while (1)
	{
		int count;

		if (!mask[0])
		{
			break;
		}
		count = mask[0];
		while (count-- > 0)
		{
			*write++ = *read++;
		}
		if (!mask[1])
		{
			break;
		}
		write += mask[1];
		mask += 2;
	}
}

// ===== the commands =====

// every one of these runs its command and tells where the next one is
static const void* FX_CmdSprite(fxRun_t* run, const fxRunShader_t* shader)
{
	FX_RenderSprite(run, shader->shader);
	return shader + 1;
}

static const void* FX_CmdQuad(fxRun_t* run, const fxRunShader_t* shader)
{
	FX_RenderQuad(run, shader->shader);
	return shader + 1;
}

static const void* FX_CmdSpark(fxRun_t* run, const fxRunShader_t* shader)
{
	FX_RenderSpark(run, shader->shader);
	return shader + 1;
}

static const void* FX_CmdBeam(fxRun_t* run, const fxRunShader_t* shader)
{
	FX_RenderBeam(run, shader->shader);
	return shader + 1;
}

static const void* FX_CmdRings(fxRun_t* run, const fxRunShader_t* shader)
{
	FX_RenderRings(run, shader->shader);
	return shader + 1;
}

static const void* FX_CmdDirModel(fxRun_t* run, const fxRunShader_t* shader)
{
	FX_RenderModel(run, FX_MODEL_DIR, shader->shader);
	return shader + 1;
}

static const void* FX_CmdAnglesModel(fxRun_t* run, const fxRunShader_t* shader)
{
	FX_RenderModel(run, FX_MODEL_ANGLES, shader->shader);
	return shader + 1;
}

static const void* FX_CmdAxisModel(fxRun_t* run, const fxRunShader_t* shader)
{
	FX_RenderModel(run, FX_MODEL_AXIS, shader->shader);
	return shader + 1;
}

static const void* FX_CmdDecal(fxRun_t* run, const fxRunDecal_t* decal)
{
	FX_RenderDecal(run, decal->flags, decal->life);
	return decal + 1;
}

static const void* FX_CmdShader(fxRun_t* run, const fxRunShader_t* shader)
{
	run->shader = shader->shader;
	return shader + 1;
}

// a list follows the expression that picks from it
static const void* FX_CmdShaderList(fxRun_t* run, const fxRunShaderList_t* shaderList)
{
	const fxWord_t* next;
	const qhandle_t* list;
	float value;

	next = FX_RunMath(run, (const fxWord_t*)(shaderList + 1), &value);
	list = (const qhandle_t*)next;
	run->shader = list[FX_ListIndex(value, (int)shaderList->count)];
	return next + shaderList->count;
}

static const void* FX_CmdModel(fxRun_t* run, const fxRunModel_t* model)
{
	run->model = model->model;
	return model + 1;
}

static const void* FX_CmdModelList(fxRun_t* run, const fxRunModelList_t* modelList)
{
	const fxWord_t* next;
	const qhandle_t* list;
	float value;

	next = FX_RunMath(run, (const fxWord_t*)(modelList + 1), &value);
	list = (const qhandle_t*)next;
	run->model = list[FX_ListIndex(value, (int)modelList->count)];
	return next + modelList->count;
}

static const void* FX_CmdSoundList(fxRun_t* run, const fxRunSoundList_t* sound)
{
	unsigned int index;

	index = (unsigned int)FX_Rand() % sound->count;
	FX_PlaySound(run, sound->list[index]);
	return (const fxWord_t*)(sound->list + sound->count);
}

static const void* FX_CmdSound(fxRun_t* run, const fxRunSound_t* sound)
{
	FX_PlaySound(run, sound->handle);
	return sound + 1;
}

static const void* FX_CmdLoopSound(fxRun_t* run, const fxRunLoopSound_t* loopSound)
{
	FX_PlayLoopSound(run, loopSound->handle);
	return loopSound + 1;
}

static const void* FX_CmdColor(fxRun_t* run, const fxRunColor_t* color)
{
	run->color[0] = color->value[0];
	run->color[1] = color->value[1];
	run->color[2] = color->value[2];
	return color + 1;
}

static const void* FX_CmdColorList(fxRun_t* run, const fxRunColorList_t* colorList)
{
	const fxWord_t* next;
	const byte* list;
	const byte* color;

	next = FX_RunMath(run, (const fxWord_t*)(colorList + 1), &run->t0);
	list = (const byte*)next;
	color = &list[FX_ListIndex(run->t0, (int)colorList->count) * 4];
	run->color[0] = color[0];
	run->color[1] = color[1];
	run->color[2] = color[2];
	return next + colorList->count;
}

static const void* FX_CmdColorBlend(fxRun_t* run, const fxRunColorBlend_t* colorBlend)
{
	const fxWord_t* next;
	const byte* list;
	const byte* start;
	const byte* end;
	float value;
	int count;
	int index;
	int blend;
	int c;

	count = (int)colorBlend->count;
	next = FX_RunMath(run, (const fxWord_t*)(colorBlend + 1), &value);
	list = (const byte*)next;

	// the value runs from the first color to the last
	value *= count - 1;
	index = FX_ListIndex(value, count);
	blend = (int)((value - index) * 256.0f);
	if (blend < 0)
	{
		blend = 0;
	}
	if (blend > 255)
	{
		blend = 255;
	}
	start = &list[index * 4];
	end = &list[((index + 1) % count) * 4];
	for (c = 0; c < 3; c++)
	{
		run->color[c] = (byte)(start[c] + (((end[c] - start[c]) * blend) >> 8));
	}
	return next + colorBlend->count;
}

static const void* FX_CmdColorHue(fxRun_t* run, const fxWord_t* data)
{
	const fxWord_t* next;
	float value;
	float deg;
	float angle;
	float v;
	int part;

	next = FX_RunMath(run, data, &value);

	// a turn of the wheel in three arcs of 120 degrees
	deg = value * 360.0f;
	part = (int)floor(deg / 120.0f);
	deg -= part * 120.0f;
	angle = DEG2RAD(deg);
	v = (float)((cos(angle) / cos((M_PI / 3) - angle)) + 1.0) / 3.0f;

	// q3mme closed the turn with its third arc: anything beyond 240 is blue
	part %= 3;
	if (part < 0)
	{
		part += 3;
	}
	if (part == 0)
	{
		run->color[0] = (byte)(v * 255);
		run->color[1] = (byte)((1 - v) * 255);
		run->color[2] = 0;
	}
	else if (part == 1)
	{
		run->color[0] = 0;
		run->color[1] = (byte)(v * 255);
		run->color[2] = (byte)((1 - v) * 255);
	}
	else
	{
		run->color[0] = (byte)((1 - v) * 255);
		run->color[1] = 0;
		run->color[2] = (byte)(v * 255);
	}
	return next;
}

static const void* FX_CmdColorMath(fxRun_t* run, const fxRunColorMath_t* colorMath)
{
	const fxWord_t* next;
	byte* color;
	float value;
	int index;

	index = colorMath->index;
	if (index > 3)
	{
		index = 3;
	}
	next = FX_RunMath(run, (const fxWord_t*)(colorMath + 1), &value);
	color = run->color + index;
	if (value < 0.0f)
	{
		color[0] = 0;
	}
	else if (value > 1.0f)
	{
		color[0] = 255;
	}
	else
	{
		color[0] = (byte)(255 * value);
	}
	return next;
}

static const void* FX_CmdColorScale(fxRun_t* run, const fxWord_t* data)
{
	const fxWord_t* next;
	float value;
	int s;

	next = FX_RunMath(run, data, &value);
	s = (int)(255 * value);
	if (s < 0)
	{
		s = 0;
	}
	if (s > 256)
	{
		s = 256;
	}
	run->color[0] = (byte)((s * run->color[0]) >> 8);
	run->color[1] = (byte)((s * run->color[1]) >> 8);
	run->color[2] = (byte)((s * run->color[2]) >> 8);
	return next;
}

static const void* FX_CmdColorFade(fxRun_t* run, const fxRunColorFade_t* colorFade)
{
	float s;

	if (run->lerp > colorFade->delay)
	{
		s = 255.0f - (run->lerp - colorFade->delay) * 255.0f * (1.0f / (1.0f - colorFade->delay));
		if (s < 0.0f)
		{
			s = 0.0f;
		}
		if (s > 255.0f)
		{
			s = 255.0f;
		}
		run->color[0] = (byte)(((int)s * run->color[0]) >> 8);
		run->color[1] = (byte)(((int)s * run->color[1]) >> 8);
		run->color[2] = (byte)(((int)s * run->color[2]) >> 8);
	}
	return colorFade + 1;
}

static const void* FX_CmdAlphaFade(fxRun_t* run, const fxRunAlphaFade_t* alphaFade)
{
	int s;

	if (run->lerp > alphaFade->delay)
	{
		s = 255 + (int)((run->lerp - alphaFade->delay) * alphaFade->scale);
		if (s < 0)
		{
			s = 0;
		}
		run->color[3] = (byte)((s * run->color[3]) >> 8);
	}
	return alphaFade + 1;
}

static const void* FX_CmdVibrate(fxRun_t* run, const fxRunVibrate_t* vibrate)
{
	FX_Vibrate(run->origin, vibrate->strength);
	return vibrate + 1;
}

static const void* FX_CmdValue(fxRun_t* run, const fxRunValue_t* value)
{
	return FX_RunMath(run, (const fxWord_t*)(value + 1), FX_FloatDst(run, value->dst));
}

static const void* FX_CmdClear(fxRun_t* run, const fxRunClear_t* clear)
{
	VectorClear(FX_FloatDst(run, clear->dst));
	return clear + 1;
}

static const void* FX_CmdScale(fxRun_t* run, const fxRunScale_t* scale)
{
	const fxWord_t* next;
	float v;

	next = FX_RunMath(run, (const fxWord_t*)(scale + 1), &v);
	VectorScale(FX_FloatSrc(run, scale->src), v, FX_FloatDst(run, scale->dst));
	return next;
}

static const void* FX_CmdAddScale(fxRun_t* run, const fxRunAddScale_t* addScale)
{
	const fxWord_t* next;
	float v;

	next = FX_RunMath(run, (const fxWord_t*)(addScale + 1), &v);
	VectorMA(FX_FloatSrc(run, addScale->src), v, FX_FloatSrc(run, addScale->scale),
	         FX_FloatDst(run, addScale->dst));
	return next;
}

static const void* FX_CmdSubScale(fxRun_t* run, const fxRunAddScale_t* subScale)
{
	const fxWord_t* next;
	float v;

	next = FX_RunMath(run, (const fxWord_t*)(subScale + 1), &v);
	VectorMA(FX_FloatSrc(run, subScale->src), -v, FX_FloatSrc(run, subScale->scale),
	         FX_FloatDst(run, subScale->dst));
	return next;
}

static const void* FX_CmdAdd(fxRun_t* run, const fxRunAdd_t* add)
{
	VectorAdd(FX_FloatSrc(run, add->src1), FX_FloatSrc(run, add->src2), FX_FloatDst(run, add->dst));
	return add + 1;
}

static const void* FX_CmdSub(fxRun_t* run, const fxRunAdd_t* sub)
{
	VectorSubtract(FX_FloatSrc(run, sub->src1), FX_FloatSrc(run, sub->src2), FX_FloatDst(run, sub->dst));
	return sub + 1;
}

static const void* FX_CmdRotateAround(fxRun_t* run, const fxRunRotateAround_t* rotateAround)
{
	const fxWord_t* next;
	float v;

	next = FX_RunMath(run, (const fxWord_t*)(rotateAround + 1), &v);
	RotatePointAroundVector(FX_FloatDst(run, rotateAround->dst), FX_FloatSrc(run, rotateAround->dir),
	                        FX_FloatSrc(run, rotateAround->src), v);
	return next;
}

static const void* FX_CmdCopy(fxRun_t* run, const fxRunCopy_t* copy)
{
	VectorCopy(FX_FloatSrc(run, copy->src), FX_FloatDst(run, copy->dst));
	return copy + 1;
}

static const void* FX_CmdInverse(fxRun_t* run, const fxRunInverse_t* inverse)
{
	const float* src = FX_FloatSrc(run, inverse->src);
	float* dst = FX_FloatDst(run, inverse->dst);

	dst[0] = -src[0];
	dst[1] = -src[1];
	dst[2] = -src[2];
	return inverse + 1;
}

static const void* FX_CmdNormalize(fxRun_t* run, const fxRunNormalize_t* normalize)
{
	VectorNormalize2(FX_FloatSrc(run, normalize->src), FX_FloatDst(run, normalize->dst));
	return normalize + 1;
}

static const void* FX_CmdPerpendicular(fxRun_t* run, const fxRunPerpendicular_t* perpendicular)
{
	PerpendicularVector(FX_FloatDst(run, perpendicular->dst), FX_FloatSrc(run, perpendicular->src));
	return perpendicular + 1;
}

static const void* FX_CmdWobble(fxRun_t* run, const fxRunWobble_t* wobble)
{
	const fxWord_t* next;
	vec3_t      axis[3];
	float       v;
	float       s;

	next = FX_RunMath(run, (const fxWord_t*)(wobble + 1), &v);

	// somewhere inside a cone around the vector, as wide as the angle
	VectorCopy(FX_FloatSrc(run, wobble->src), axis[0]);
	RotateAroundDirection(axis, FX_Random() * 360);
	s = (float)cos(DEG2RAD(v));
	VectorScale(axis[0], s, FX_FloatDst(run, wobble->dst));
	s = (float)sin(DEG2RAD(v));
	VectorMA(FX_FloatDst(run, wobble->dst), s, axis[2], FX_FloatDst(run, wobble->dst));
	return next;
}

static const void* FX_CmdMakeAngles(fxRun_t* run, const fxRunMakeAngles_t* makeAngles)
{
	vectoangles(FX_FloatSrc(run, makeAngles->src), FX_FloatDst(run, makeAngles->dst));
	return makeAngles + 1;
}

static const void* FX_CmdRandom(fxRun_t* run, const fxRunRandom_t* random)
{
	float* dst = FX_FloatDst(run, random->dst);
	float yaw = FX_Random() * 2 * M_PI;
	float pitch = FX_Random() * 2 * M_PI;

	dst[0] = (float)(cos(pitch) * cos(yaw));
	dst[1] = (float)(cos(pitch) * sin(yaw));
	dst[2] = (float)(-sin(pitch));
	return random + 1;
}

// vectorList: the math picks one of the vectors that follow it
static const void* FX_CmdVectorList(fxRun_t* run, const fxRunVectorList_t* vectorList)
{
	const fxWord_t* next;
	const float* list;
	const float* picked;
	float value;

	next = FX_RunMath(run, (const fxWord_t*)(vectorList + 1), &value);
	list = (const float*)next;
	// a plain pointer: the copy of the QVM takes none with a sum in it
	picked = list + FX_ListIndex(value, (int)vectorList->count) * 3;
	VectorCopy(picked, FX_FloatDst(run, vectorList->dst));
	return next + vectorList->count * 3;
}

static const void* FX_CmdSolid(fxRun_t* run, const fxRunSolid_t* solid)
{
	*FX_FloatDst(run, solid->dst) =
	        (trap_CM_PointContents(FX_FloatSrc(run, solid->src), 0) & CONTENTS_SOLID) ? 1.0f : 0.0f;
	return solid + 1;
}

// how late a particle is born, in ms
static int FX_Delay(float delay)
{
	if (delay <= 0.0f)
	{
		return (delay < -60.0f) ? -60000 : (int)(delay * 1000.0f);
	}
	return (delay > 60.0f) ? 60000 : (int)(delay * 1000.0f);
}

// A particle is born: it gets a copy of what its script reads, and it is run
// from FX_FrameEnd on.
static const void* FX_CmdEmitter(fxRun_t* run, const fxRunEmitter_t* emitter)
{
	fxEntity_t* entity;
	float life;
	int i;

	// the delay was for this one
	life = run->delay;
	run->delay = 0.0f;

	if (fx.entityLive >= FX_MAX_ENTITIES)
	{
		FX_Warn("%d particles are alive already: none are born until some are gone", FX_MAX_ENTITIES);
		return (const fxWord_t*)((const char*)emitter + emitter->size);
	}
	entity = FX_Alloc(emitter->allocSize);
	if (entity)
	{
		fx.entityLive++;
		fx.stats.bornAny++;
		entity->next = fx.entityNew;
		fx.entityNew = entity;

		entity->startTime = fx.time + FX_Delay(life);
		FX_RunMath(run, (const fxWord_t*)(emitter + 1), &life);
		entity->lifeScale = (life > 0.0f) ? 1.0f / (life * 1000.0f) : 1000.0f;
		entity->traceTime = 0;
		entity->moveTime = 0;
		entity->flags = 0;
		entity->lastFloor = 0;
		entity->lastLife = 0;
		VectorCopy(run->origin, entity->lastOrigin);
		if ((emitter->flags & FX_EMIT_TRACE) && !(emitter->flags & FX_EMIT_DRAG))
		{
			fx.stats.born++;
		}
		VectorCopy(run->origin, entity->origin);
		VectorCopy(run->velocity, entity->velocity);
		entity->emitter = emitter;
		entity->bounces = 0;
		VectorClear(entity->turn);
		VectorClear(entity->turnRate);
		entity->gibSpeed = 0.0f;
		if (emitter->flags & FX_EMIT_GIB)
		{
			entity->gibSpeed = *FX_FloatDst(run, emitter->gibRate);
		}
		if (emitter->flags & FX_EMIT_TURN)
		{
			// it turns from the angles it is born with, by what the three numbers say now
			float speed = VectorLength(run->velocity);

			VectorCopy(run->angles, entity->angles);
			for (i = 0; i < 3; i++)
			{
				entity->turn[i] = *FX_FloatDst(run, emitter->turn[i]);
			}
			entity->turnTime = 0;
			// by the speed it goes: the turn of a piece is as fast as it flies,
			// so a blast that throws it again turns it by the speed it gives it
			if (speed > 0.0f)
			{
				VectorScale(entity->turn, 1.0f / speed, entity->turnRate);
			}
		}
		FX_MaskInput(emitter->mask, (const char*)run + FX_STATE_OFS, entity + 1);
	}
	return (const fxWord_t*)((const char*)emitter + emitter->size);
}

static const void* FX_CmdRepeat(fxRun_t* run, const fxRunRepeat_t* repeat)
{
	const fxWord_t* next;
	float v;
	float loopScale;
	int i;
	int count;

	next = FX_RunMath(run, (const fxWord_t*)(repeat + 1), &v);
	count = (int)v;
	if (count < 0)
	{
		count = 0;
	}
	if (count > FX_MAX_REPEAT)
	{
		FX_Warn("a repeat of %d is cut to %d", (int)v, FX_MAX_REPEAT);
		count = FX_MAX_REPEAT;
	}
	loopScale = (count > 0) ? 1.0f / (float)count : 0.0f;
	for (i = 0; i < count; i++)
	{
		run->loop = i * loopScale;
		FX_RunCode(run, next);
		if (fx.stop)
		{
			break;
		}
	}
	return (const fxWord_t*)((const char*)repeat + repeat->size);
}

static const void* FX_CmdIf(fxRun_t* run, const fxRunIf_t* runIf)
{
	const fxWord_t* next;
	float v;
	int i;

	next = (const fxWord_t*)(runIf + 1);
	for (i = 0; i < runIf->testCount; i++)
	{
		const fxWord_t* blockSize;

		next = FX_RunMath(run, next, &v);
		blockSize = next;
		next = blockSize + 1;
		if (v != 0.0f)
		{
			FX_RunCode(run, next);
			return (const fxWord_t*)((const char*)runIf + runIf->size);
		}
		// over the block of this test
		next = (const fxWord_t*)((const char*)next + *blockSize);
	}
	// No test held and there is an else: its block runs as a block of its own,
	// so that the halt which closes it does not close the whole script. In
	// q3mme it did: nothing after an if with an else was ever run.
	if (runIf->elseStep)
	{
		FX_RunCode(run, next);
	}
	return (const void*)((const char*)runIf + runIf->size);
}

static const void* FX_CmdSkip(const fxRunSkip_t* skip)
{
	// nothing to run: the block is only run by request
	return (const fxWord_t*)((const char*)skip + skip->size);
}

static const void* FX_CmdDistance(fxRun_t* run, const fxRunDistance_t* distance)
{
	fxActiveDistance_t* active;
	vec3_t      delta;
	vec3_t      realOrigin;
	float       lengthScale;
	int         steps;

	if (run->entity && (run->entity->flags & FX_ENT_STATIONARY))
	{
		return (const fxWord_t*)((const char*)distance + distance->size);
	}
	active = (fxActiveDistance_t*)FX_GetActive(run->key, FX_Key(distance), sizeof(*active));
	if (!active)
	{
		return (const fxWord_t*)((const char*)distance + distance->size);
	}

	if (!active->beenUsed)
	{
		// the first time: remember where it is, nothing to do yet
		active->beenUsed = qtrue;
		VectorCopy(run->origin, active->lastOrigin);
		return (const fxWord_t*)((const char*)distance + distance->size);
	}

	// active->distance is how far it went since the last one was dropped
	VectorSubtract(run->origin, active->lastOrigin, delta);
	lengthScale = VectorNormalize(delta);
	active->distance += lengthScale;
	VectorCopy(run->origin, realOrigin);
	for (steps = 0;; steps++)
	{
		const fxWord_t* mathEnd;
		float step;

		if (steps >= FX_MAX_STEPS || fx.stop)
		{
			// it jumped too far in one frame: what lies between is skipped
			active->distance = 0.0f;
			break;
		}
		mathEnd = FX_RunMath(run, (const fxWord_t*)(distance + 1), &step);
		if (step <= 0.0f || active->distance < step)
		{
			break;
		}
		active->distance -= step;
		// that far back from where it is now
		VectorMA(realOrigin, -active->distance, delta, run->origin);
		FX_RunCode(run, mathEnd);
	}
	VectorCopy(realOrigin, active->lastOrigin);
	VectorCopy(realOrigin, run->origin);
	return (const void*)((const char*)distance + distance->size);
}

// An interval that nobody looks at for a frame must not forget where it was:
// a script does not always come every frame (a shaft the server tells of
// comes with its events only). q3mme threw every state away that no script
// looked at for a frame, so an interval only held from frame to frame. Here
// it waits this long past its time for the script to come back, and then no
// more than one step is made up, so a pause does not end in a burst.
#define FX_INTERVAL_WAIT      150

static const void* FX_CmdInterval(fxRun_t* run, const fxRunInterval_t* interval)
{
	fxActiveInterval_t* active;
	fxActive_t* head;
	const fxWord_t* mathNext;
	float i;
	int steps;
	int most;

	active = (fxActiveInterval_t*)FX_GetActive(run->key, FX_Key(interval), sizeof(*active));
	if (!active)
	{
		return (const fxWord_t*)((const char*)interval + interval->size);
	}
	head = (fxActive_t*)active - 1;

	// the first time this state is looked at: now, and the next one an interval from now
	if (!active->beenUsed)
	{
		mathNext = FX_RunMath(run, (const fxWord_t*)(interval + 1), &i);
		if (i > 0.0f)
		{
			active->beenUsed = qtrue;
			FX_RunCode(run, mathNext);
			active->nextTime = fx.time + (int)(i * 1000);
		}
	}
	else
	{
		// steps missed while the script came every frame are made up; what went by while it did not come is not
		most = head->idle ? 1 : FX_MAX_STEPS;
		for (steps = 0; active->nextTime <= fx.time; steps++)
		{
			if (steps >= most || fx.stop)
			{
				break;
			}
			mathNext = FX_RunMath(run, (const fxWord_t*)(interval + 1), &i);
			if (i <= 0.0f)
			{
				break;
			}
			FX_RunCode(run, mathNext);
			// never less than a millisecond, or it would never end
			active->nextTime += ((int)(i * 1000) > 0) ? (int)(i * 1000) : 1;
		}
		if (head->idle && steps == 1 && !fx.stop && active->nextTime <= fx.time)
		{
			// back after more than a step went by: that one is done, the ones under it are not made up
			active->nextTime = fx.time + (((int)(i * 1000) > 0) ? (int)(i * 1000) : 1);
		}
	}

	head->idle = qfalse;
	head->until = active->beenUsed ? active->nextTime + FX_INTERVAL_WAIT : 0;
	return (const fxWord_t*)((const char*)interval + interval->size);
}

static const void* FX_CmdOnce(fxRun_t* run, const fxRunOnce_t* once)
{
	fxActiveOnce_t* active;

	active = (fxActiveOnce_t*)FX_GetActive(run->key, FX_Key(once), sizeof(*active));
	if (active && !active->beenUsed)
	{
		active->beenUsed = qtrue;
		FX_RunCode(run, (const fxWord_t*)(once + 1));
	}
	return (const fxWord_t*)((const char*)once + once->size);
}

static const void* FX_CmdPushParent(fxRun_t* run, const fxRunPush_t* push)
{
	const float* input = (const float*)((const char*)run + push->offset);
	int i;

	if (run->stackUsed + push->count > FX_STACK_SIZE)
	{
		FX_Warn("a script pushes more than the stack holds");
		return push + 1;
	}
	for (i = push->count; i > 0; i--)
	{
		run->stackData[run->stackUsed++] = *input++;
	}
	return push + 1;
}

static const void* FX_CmdPush(fxRun_t* run, const fxRunPush_t* push)
{
	const float* input = (const float*)((const char*)run + push->offset);
	int i;

	if (run->stackUsed + push->count > FX_STACK_SIZE)
	{
		FX_Warn("a script pushes more than the stack holds");
		return push + 1;
	}
	for (i = push->count; i > 0; i--)
	{
		run->stackData[run->stackUsed++] = *input++;
	}
	return push + 1;
}

static const void* FX_CmdPop(fxRun_t* run, const fxRunPop_t* pop)
{
	float* output = (float*)((char*)run + pop->offset);
	int i;

	if (run->stackUsed - pop->count < 0)
	{
		FX_Warn("a script pops more than it pushed");
		return pop + 1;
	}
	for (i = pop->count; i > 0; i--)
	{
		output[i - 1] = run->stackData[--run->stackUsed];
	}
	return pop + 1;
}

static const void* FX_CmdScript(fxRun_t* run, const fxRunScript_t* script)
{
	const fxWord_t* code;

	code = FX_ScriptCode(script->handle);
	if (code)
	{
		FX_RunCode(run, code);
	}
	return script + 1;
}

// ===== the interpreter =====

static void FX_RunCode(fxRun_t* run, const fxWord_t* data)
{
	if (++fx.runDepth > FX_MAX_RUN_DEPTH)
	{
		FX_Warn("scripts call each other too deep");
		fx.runDepth--;
		return;
	}

	while (!fx.stop)
	{
		int cmd = *data++;

		switch (cmd)
		{
		case fxCmdHalt:
			fx.runDepth--;
			return;

		case fxCmdSkip:
			data = FX_CmdSkip((const fxRunSkip_t*)data);
			break;

		case fxCmdKill:
			if (run->entity)
			{
				run->entity->flags |= FX_ENT_DEAD;
			}
			fx.runDepth--;
			return;

		case fxCmdEmitter:
			data = FX_CmdEmitter(run, (const fxRunEmitter_t*)data);
			break;

		case fxCmdRepeat:
			data = FX_CmdRepeat(run, (const fxRunRepeat_t*)data);
			break;

		case fxCmdDistance:
			data = FX_CmdDistance(run, (const fxRunDistance_t*)data);
			break;

		case fxCmdInterval:
			data = FX_CmdInterval(run, (const fxRunInterval_t*)data);
			break;

		case fxCmdIf:
			data = FX_CmdIf(run, (const fxRunIf_t*)data);
			break;

		case fxCmdOnce:
			data = FX_CmdOnce(run, (const fxRunOnce_t*)data);
			break;

		case fxCmdLight:
			FX_RenderLight(run);
			break;

		case fxCmdSprite:
			data = FX_CmdSprite(run, (const fxRunShader_t*)data);
			break;

		case fxCmdQuad:
			data = FX_CmdQuad(run, (const fxRunShader_t*)data);
			break;

		case fxCmdSpark:
			data = FX_CmdSpark(run, (const fxRunShader_t*)data);
			break;

		case fxCmdBeam:
			data = FX_CmdBeam(run, (const fxRunShader_t*)data);
			break;

		case fxCmdRings:
			data = FX_CmdRings(run, (const fxRunShader_t*)data);
			break;

		case fxCmdAxisModel:
			data = FX_CmdAxisModel(run, (const fxRunShader_t*)data);
			break;

		case fxCmdAnglesModel:
			data = FX_CmdAnglesModel(run, (const fxRunShader_t*)data);
			break;

		case fxCmdDirModel:
			data = FX_CmdDirModel(run, (const fxRunShader_t*)data);
			break;

		case fxCmdDecal:
			data = FX_CmdDecal(run, (const fxRunDecal_t*)data);
			break;

		case fxCmdTrace:
			FX_RenderTrace(run);
			break;

		case fxCmdScript:
			data = FX_CmdScript(run, (const fxRunScript_t*)data);
			break;

		case fxCmdColor:
			data = FX_CmdColor(run, (const fxRunColor_t*)data);
			break;

		case fxCmdColorList:
			data = FX_CmdColorList(run, (const fxRunColorList_t*)data);
			break;

		case fxCmdColorBlend:
			data = FX_CmdColorBlend(run, (const fxRunColorBlend_t*)data);
			break;

		case fxCmdColorMath:
			data = FX_CmdColorMath(run, (const fxRunColorMath_t*)data);
			break;

		case fxCmdColorScale:
			data = FX_CmdColorScale(run, data);
			break;

		case fxCmdColorHue:
			data = FX_CmdColorHue(run, data);
			break;

		case fxCmdShader:
			data = FX_CmdShader(run, (const fxRunShader_t*)data);
			break;

		case fxCmdShaderList:
			data = FX_CmdShaderList(run, (const fxRunShaderList_t*)data);
			break;

		case fxCmdModel:
			data = FX_CmdModel(run, (const fxRunModel_t*)data);
			break;

		case fxCmdModelList:
			data = FX_CmdModelList(run, (const fxRunModelList_t*)data);
			break;

		case fxCmdSound:
			data = FX_CmdSound(run, (const fxRunSound_t*)data);
			break;

		case fxCmdSoundList:
			data = FX_CmdSoundList(run, (const fxRunSoundList_t*)data);
			break;

		case fxCmdLoopSound:
			data = FX_CmdLoopSound(run, (const fxRunLoopSound_t*)data);
			break;

		case fxCmdVibrate:
			data = FX_CmdVibrate(run, (const fxRunVibrate_t*)data);
			break;

		case fxCmdAlphaFade:
			data = FX_CmdAlphaFade(run, (const fxRunAlphaFade_t*)data);
			break;

		case fxCmdColorFade:
			data = FX_CmdColorFade(run, (const fxRunColorFade_t*)data);
			break;

		case fxCmdPush:
			data = FX_CmdPush(run, (const fxRunPush_t*)data);
			break;

		case fxCmdPop:
			data = FX_CmdPop(run, (const fxRunPop_t*)data);
			break;

		case fxCmdPushParent:
			data = FX_CmdPushParent(run, (const fxRunPush_t*)data);
			break;

		case fxCmdAdd:
			data = FX_CmdAdd(run, (const fxRunAdd_t*)data);
			break;

		case fxCmdSub:
			data = FX_CmdSub(run, (const fxRunAdd_t*)data);
			break;

		case fxCmdAddScale:
			data = FX_CmdAddScale(run, (const fxRunAddScale_t*)data);
			break;

		case fxCmdSubScale:
			data = FX_CmdSubScale(run, (const fxRunAddScale_t*)data);
			break;

		case fxCmdRotateAround:
			data = FX_CmdRotateAround(run, (const fxRunRotateAround_t*)data);
			break;

		case fxCmdScale:
			data = FX_CmdScale(run, (const fxRunScale_t*)data);
			break;

		case fxCmdCopy:
			data = FX_CmdCopy(run, (const fxRunCopy_t*)data);
			break;

		case fxCmdRandom:
			data = FX_CmdRandom(run, (const fxRunRandom_t*)data);
			break;

		case fxCmdWobble:
			data = FX_CmdWobble(run, (const fxRunWobble_t*)data);
			break;

		case fxCmdNormalize:
			data = FX_CmdNormalize(run, (const fxRunNormalize_t*)data);
			break;

		case fxCmdPerpendicular:
			data = FX_CmdPerpendicular(run, (const fxRunPerpendicular_t*)data);
			break;

		case fxCmdMakeAngles:
			data = FX_CmdMakeAngles(run, (const fxRunMakeAngles_t*)data);
			break;

		case fxCmdInverse:
			data = FX_CmdInverse(run, (const fxRunInverse_t*)data);
			break;

		case fxCmdClear:
			data = FX_CmdClear(run, (const fxRunClear_t*)data);
			break;

		case fxCmdValue:
			data = FX_CmdValue(run, (const fxRunValue_t*)data);
			break;

		case fxCmdVectorList:
			data = FX_CmdVectorList(run, (const fxRunVectorList_t*)data);
			break;

		case fxCmdSolid:
			data = FX_CmdSolid(run, (const fxRunSolid_t*)data);
			break;

		default:
			FX_Warn("unknown command %d", cmd);
			fx.runDepth--;
			return;
		}
	}

	fx.runDepth--;
}

// ===== the particles =====

// where the last trace left the particle is still good: it simply moves on
static void FX_MoveOn(fxRun_t* run, float moveTime, float gravity)
{
	VectorMA(run->entity->origin, moveTime, run->entity->velocity, run->origin);
	run->origin[2] -= moveTime * moveTime * gravity;
	VectorCopy(run->entity->velocity, run->velocity);
	run->velocity[2] -= 2 * moveTime * gravity;
}

// Runs every particle of a list for this frame. What died is unlinked from
// the list and freed. Returns the last one that survived.
static fxEntity_t* FX_RunEntities(fxEntity_t** list)
{
	fxEntity_t* lastEntity;
	fxRun_t run;
	trace_t tr;
	vec3_t oldOrigin;
	vec3_t oldVelocity;
	vec3_t newOrigin;
	vec3_t traceMin;
	vec3_t traceMax;
	float deltaTime;
	float moveTime;
	float hitTime;
	float traceFrom;       // when the particle was where the trace of the frame begins
	int movePasses;
	const fxRunEmitter_t* emitter;
	vec3_t hit;

	// what no mask brings a particle starts at zero, not at what is on the
	// stack or at what the particle before left
	memset(&run, 0, sizeof(run));

	lastEntity = NULL;

	for (; list[0]; list = &list[0]->next)
	{
	runNext:
		run.entity = list[0];
		fx.last.entityCount++;
		fx.last.entitySize += FX_BlockSize(run.entity);

		deltaTime = (float)(fx.time - run.entity->startTime) + fx.timeFraction;
		run.lerp = deltaTime * run.entity->lifeScale;
		if (run.lerp >= 1.0f)
		{
			run.entity->flags |= FX_ENT_DEAD;
		}
		else if (deltaTime < 0)
		{
			// born in a frame that has not come yet
			lastEntity = run.entity;
			continue;
		}

		run.shaderTime = run.entity->startTime;
		run.life = deltaTime * 0.001f;
		run.key = FX_Key(run.entity);
		run.loop = 0;
		// what was delayed was for the particle before
		run.delay = 0.0f;
		run.bounced = (float)run.entity->bounces;
		run.stackUsed = 0;
		emitter = run.entity->emitter;

		if (!(emitter->flags & FX_EMIT_MOVE))
		{
			VectorCopy(run.entity->origin, run.origin);
			VectorCopy(run.entity->velocity, run.velocity);
			goto runEntity;
		}
		else if (emitter->flags & FX_EMIT_DRAG)
		{
			// moveDrag: its velocity is a way, covered ever more slowly, all of it
			// in dragStop seconds: by its age it has gone the share
			// 1 - (1 - age / dragStop) ^ 2 of it. What is left is settling over
			// its life, and the gravity has it all along, as it has every piece
			float gone = (emitter->dragStop > 0.0f) ? run.life / emitter->dragStop : 1.0f;
			float left;

			if (gone > 1.0f)
			{
				gone = 1.0f;
			}
			left = 1.0f - gone;
			VectorCopy(run.entity->origin, run.origin);
			VectorMA(run.origin, 1.0f - left * left, run.entity->velocity, run.origin);
			run.origin[2] -= emitter->dragFall * run.lerp + emitter->gravity * run.life * run.life;
			// how fast it is there: for a script that asks
			VectorCopy(run.entity->velocity, run.velocity);
			VectorScale(run.velocity, (emitter->dragStop > 0.0f) ? 2.0f * left / emitter->dragStop : 0.0f,
			            run.velocity);
			run.velocity[2] -= emitter->dragFall * run.entity->lifeScale * 1000.0f
			                   + 2.0f * emitter->gravity * run.life;

			// the ground, a wall: there it ends, with what its impact does there
			if (emitter->flags & FX_EMIT_TRACE)
			{
				trap_CM_BoxTrace(&tr, run.entity->lastOrigin, run.origin, vec3_origin, vec3_origin, 0, CONTENTS_SOLID);
				if (tr.fraction < 1.0f || tr.startsolid)
				{
					run.entity->flags |= FX_ENT_DEAD;
					VectorCopy(tr.endpos, run.origin);
					VectorCopy(tr.plane.normal, run.dir);
					if (emitter->impactRun && !tr.allsolid)
					{
						FX_MaskOutput(emitter->mask, run.entity + 1, (char*)&run + FX_STATE_OFS);
						VectorCopy(tr.endpos, run.origin);
						VectorCopy(tr.plane.normal, run.dir);
						fx.stop = qfalse;
						FX_RunCode(&run, (const fxWord_t*)emitter + emitter->impactRun);
					}
				}
			}
			goto runEntity;
		}
		else if (!(emitter->flags & FX_EMIT_TRACE))
		{
			// no trace: where the parabola of the gravity has it by now
			VectorMA(run.entity->origin, run.life, run.entity->velocity, run.origin);
			VectorCopy(run.entity->velocity, run.velocity);
			run.velocity[2] -= 2 * run.life * emitter->gravity;
			run.origin[2] -= run.life * run.life * emitter->gravity;
			goto runEntity;
		}
		else if (run.entity->flags & FX_ENT_STATIONARY)
		{
			VectorCopy(run.entity->origin, run.origin);
			if ((emitter->flags & FX_EMIT_SINK) && run.lerp > emitter->sinkDelay)
			{
				run.origin[2] -= emitter->sinkDepth * (run.lerp - emitter->sinkDelay);
			}
			VectorClear(run.velocity);
			goto runEntity;
		}

		moveTime = run.life - run.entity->moveTime;
		// still inside the range the last trace covered: no new trace needed
		if (!moveTime || moveTime < run.entity->traceTime)
		{
			FX_MoveOn(&run, moveTime, emitter->gravity);
			goto runEntity;
		}

		// how far the particle may go before the next trace
		for (movePasses = 2; movePasses >= 0; movePasses--)
		{
			float addTime;
			float sag;

			// where the last trace ended
			VectorMA(run.entity->origin, run.entity->traceTime, run.entity->velocity, oldOrigin);
			oldOrigin[2] -= run.entity->traceTime * run.entity->traceTime * emitter->gravity;
			VectorCopy(run.entity->velocity, oldVelocity);
			oldVelocity[2] -= 2 * run.entity->traceTime * emitter->gravity;

			addTime = 0.001f * movePasses * (30 + (FX_Rand() & 15));

			// while it still rises: until the rise ends
			if (oldVelocity[2] > 0)
			{
				float left = oldVelocity[2] / (2 * emitter->gravity);

				if (left < addTime)
				{
					addTime = left;
				}
			}

			// The way of a particle lies above the straight line from where it
			// is to where it is addTime on: at most a quarter of what gravity
			// takes off it in addTime. That line is traced, with that much
			// room above it and nothing below it.
			// q3mme traced the tangent with a box reaching far below the
			// particle. That box began inside the floor a fast particle was
			// about to hit, and a trace that begins in a brush does not hit it:
			// unless the floor was thick enough to hold the box it went right
			// through, and the way through the floor passed for free.
			sag = addTime * addTime * emitter->gravity;
			VectorCopy(oldOrigin, newOrigin);
			newOrigin[2] -= sag;
			VectorMA(newOrigin, addTime, oldVelocity, newOrigin);
			VectorClear(traceMin);
			VectorClear(traceMax);
			traceMax[2] = sag * 0.25f + 0.05f;
			trap_CM_BoxTrace(&tr, oldOrigin, newOrigin, traceMin, traceMax, 0, CONTENTS_SOLID);

			// in something where it begins, or stopped at once: this frame's
			// own trace is what counts then
			if (tr.allsolid || tr.startsolid || tr.fraction == 0)
			{
				break;
			}
			if (tr.fraction < 1)
			{
				addTime *= tr.fraction * 0.99f;
			}
			run.entity->traceTime += addTime;
			if (run.entity->traceTime >= moveTime)
			{
				FX_MoveOn(&run, moveTime, emitter->gravity);
				goto runEntity;
			}
		}

		// the trace of this frame; a few passes, the particle may bounce
		for (movePasses = 2; movePasses >= 0; movePasses--)
		{
			VectorMA(run.entity->origin, run.entity->traceTime, run.entity->velocity, oldOrigin);
			oldOrigin[2] -= run.entity->traceTime * run.entity->traceTime * emitter->gravity;

			VectorCopy(run.entity->origin, run.origin);
			VectorMA(run.entity->origin, moveTime, run.entity->velocity, run.origin);
			run.origin[2] -= moveTime * moveTime * emitter->gravity;

			VectorCopy(run.entity->velocity, run.velocity);
			run.velocity[2] -= 2 * moveTime * emitter->gravity;

			trap_CM_BoxTrace(&tr, oldOrigin, run.origin, vec3_origin, vec3_origin, 0, CONTENTS_SOLID);

			// the particle was at oldOrigin traceTime on its way from where it last bounced
			traceFrom = run.entity->traceTime;

			if (tr.allsolid || (tr.surfaceFlags & SURF_NOIMPACT))
			{
				// The trace began on or in something solid. So it does for a
				// particle born where the server told of a hit on a floor, to
				// the unit: on the floor itself. Where it was drawn last may
				// be out of it: from there the trace is made again, and what
				// it comes back to then is what it bounces off.
				trap_CM_BoxTrace(&tr, run.entity->lastOrigin, run.origin, vec3_origin, vec3_origin, 0, CONTENTS_SOLID);
				traceFrom = run.entity->lastLife;
				if (tr.allsolid || (tr.surfaceFlags & SURF_NOIMPACT))
				{
					run.entity->flags |= FX_ENT_INSOLID;
					goto killEntity;
				}
			}
			if (tr.fraction == 1)
			{
				goto runEntity;
			}

			// how fast it was where it hit: the velocity of the end of the pass,
			// with the gravity it lost after the hit given back. q3mme gave
			// back the gravity of before the hit, and nothing on what it only
			// lay: its pieces bounced higher with every bounce.
			hitTime = traceFrom + (moveTime - traceFrom) * tr.fraction;
			VectorCopy(run.velocity, hit);
			hit[2] += 2 * emitter->gravity * (moveTime - hitTime);

			// the first trace ends it, where it hit
			if (emitter->flags & FX_EMIT_IMPACT)
			{
				run.entity->flags |= FX_ENT_DEAD;
				VectorCopy(tr.endpos, run.origin);
			}

			// an impact is where the particle arrives. On what it only lies the
			// block would run on every pass of every frame: the gravity of a
			// pass alone is faster than any speed a script names.
			if (emitter->impactRun && tr.fraction > 0 && VectorLengthSquared(hit) > emitter->impactSpeed)
			{
				// fast enough: the block of the impact runs where it hit, with
				// how fast it went into what it hit as its velocity
				FX_MaskOutput(emitter->mask, run.entity + 1, (char*)&run + FX_STATE_OFS);
				VectorCopy(tr.endpos, run.origin);
				VectorCopy(tr.plane.normal, run.dir);
				VectorCopy(hit, run.velocity);
				fx.stop = qfalse;
				FX_RunCode(&run, (const fxWord_t*)emitter + emitter->impactRun);
			}

			if (run.entity->flags & FX_ENT_DEAD)
			{
				goto runEntity;
			}

			if (emitter->bounceFactor > 0)
			{
				float reflect;

				reflect = -2 * DotProduct(tr.plane.normal, hit);
				VectorMA(hit, reflect, tr.plane.normal, hit);
				VectorScale(hit, emitter->bounceFactor, hit);
				VectorCopy(hit, run.entity->velocity);
				VectorCopy(tr.endpos, run.entity->origin);
				run.entity->bounces++;
				run.bounced = (float)run.entity->bounces;

				// The hit takes from the turn what it takes from its flight, the
				// bounce factor. Up to where it hit it turned at its old rate, by
				// the time that went by since it last turned
				if (emitter->flags & FX_EMIT_TURN)
				{
					float hitLife = run.entity->moveTime + hitTime;
					float turned = hitLife - run.entity->turnTime;

					if (turned > 0.0f)
					{
						VectorMA(run.entity->angles, turned, run.entity->turn, run.entity->angles);
					}
					run.entity->turnTime = hitLife;
					VectorScale(run.entity->turn, emitter->bounceFactor, run.entity->turn);
				}

				if (tr.plane.normal[2] > 0)
				{
					// for fxStats: where it bounced off what lies flat
					run.entity->flags |= FX_ENT_ONFLOOR;
					run.entity->lastFloor = tr.endpos[2];
				}

				// out of speed on the floor, or with too little of it to rise
				// over the hair the engine leaves between where the trace ended
				// and what it hit: there it stays
				if (tr.plane.normal[2] > 0
				        && (VectorLengthSquared(hit) < 40
				            || hit[2] * hit[2] <= 2 * emitter->gravity * FX_OFF_SURFACE))
				{
					run.entity->flags |= FX_ENT_STATIONARY;
					VectorClear(run.entity->velocity);
					VectorCopy(run.entity->origin, run.origin);
					// and no speed from this frame on: not the one of before the hit
					VectorClear(run.velocity);
					// where the flight ends the turn ends too: the piece lies as it was made
					VectorClear(run.entity->turn);
					VectorClear(run.entity->angles);
					goto runEntity;
				}
				run.entity->moveTime += hitTime;
				moveTime = run.life - run.entity->moveTime;
				run.entity->traceTime = 0;
				continue;
			}
		}

runEntity:
		FX_MaskOutput(emitter->mask, run.entity + 1, (char*)&run + FX_STATE_OFS);
		fx.stop = qfalse;
		if (emitter->flags & FX_EMIT_TURN)
		{
			// its turn goes on from where it was, by the life gone by since
			float turned = run.life - run.entity->turnTime;

			if (turned > 0.0f)
			{
				VectorMA(run.entity->angles, turned, run.entity->turn, run.entity->angles);
			}
			run.entity->turnTime = run.life;
			VectorCopy(run.entity->angles, run.angles);
		}
		// where it is drawn now, and how far it is then on its way from where it last bounced
		VectorCopy(run.origin, run.entity->lastOrigin);
		run.entity->lastLife = run.life - run.entity->moveTime;
		// for fxStats: one that bounced off a floor and is well under where it did went through it, or over an edge
		if ((run.entity->flags & FX_ENT_ONFLOOR) && !(run.entity->flags & FX_ENT_STATIONARY)
		        && run.origin[2] < run.entity->lastFloor - 2.0f)
		{
			fx.stats.through++;
			run.entity->flags &= ~FX_ENT_ONFLOOR;
		}
		if (run.entity->flags & FX_ENT_DEAD)
		{
			if (emitter->deathRun)
			{
				FX_RunCode(&run, (const fxWord_t*)emitter + emitter->deathRun);
			}
			goto killEntity;
		}
		FX_RunCode(&run, (const fxWord_t*)emitter + emitter->emitRun);
		lastEntity = run.entity;
		continue;

	killEntity:
		// for fxStats. Not the drops, that are to end on the first thing they meet
		if ((run.entity->emitter->flags & FX_EMIT_TRACE) && !(run.entity->emitter->flags & FX_EMIT_DRAG))
		{
			if (run.entity->flags & FX_ENT_STATIONARY)
			{
				fx.stats.rest++;
			}
			else if (run.entity->flags & FX_ENT_INSOLID)
			{
				fx.stats.buried++;
			}
			else
			{
				fx.stats.inflight++;
			}
		}
		list[0] = run.entity->next;
		FX_EntityFree(run.entity);
		if (!list[0])
		{
			break;
		}
		goto runNext;
	}

	return lastEntity;
}

static void FX_KillList(fxEntity_t* list)
{
	while (list)
	{
		fxEntity_t* next = list->next;

		FX_EntityFree(list);
		list = next;
	}
}

// The blast of an explosion throws the pieces of a body the scripts made (gib),
// as CG_GibsShockwave throws the pieces of the cgame: each flies on from where
// it is, away from the blast and up, at FX_GIBS_KICK_SPEED by the size of the
// piece, weaker to the edge of the reach. blast is where it went off, from a
// hair in front of it, radius how far it reaches. Left alone: what was born in
// the last moments (the burst of this very blast), and what is behind a wall
// from the blast. Called between the run of what lives and the end of the
// frame, when every particle is where it was drawn.
void FX_GibsKick(const vec3_t blast, const vec3_t from, float radius)
{
	fxEntity_t* entity;
	fxEntity_t* next;
	vec3_t place, way, velocity;
	trace_t trace;
	float dist, fall, speed, lerp;
	qboolean still;

	for (entity = fx.entityActive; entity; entity = next)
	{
		next = entity->next;
		if (!(entity->emitter->flags & FX_EMIT_GIB))
		{
			continue;
		}
		if (entity->startTime > fx.time - FX_GIBS_KICK_YOUNG)
		{
			continue;
		}

		// where it was drawn last; what lies still is where it is. What does not
		// move at all has a velocity in name only: there is nothing to go on with
		still = ((entity->flags & FX_ENT_STATIONARY) || !(entity->emitter->flags & FX_EMIT_MOVE))
		        ? qtrue : qfalse;
		if (still)
		{
			VectorCopy(entity->origin, place);
		}
		else
		{
			VectorCopy(entity->lastOrigin, place);
		}
		VectorSubtract(place, blast, way);
		dist = VectorNormalize2(way, way);
		if (dist > radius)
		{
			continue;
		}

		// behind a wall the blast does not reach. A trace that starts in the
		// surface, or ends on the ground right under the piece, is open.
		CG_Trace(&trace, from, vec3_origin, vec3_origin, place, ENTITYNUM_NONE, CONTENTS_SOLID);
		if (trace.fraction < 1.0f && !trace.startsolid && Distance(trace.endpos, place) > 8.0f)
		{
			continue;
		}

		fall = 1.0f - dist / radius;
		if (dist < 1.0f)
		{
			VectorSet(way, 0.0f, 0.0f, 1.0f);
		}
		way[2] += FX_GIBS_KICK_UP;
		VectorNormalize(way);
		speed = FX_GIBS_KICK_SPEED * fall * entity->gibSpeed;

		// with what it still had, which is nothing where it lies
		VectorClear(velocity);
		if (!still)
		{
			VectorCopy(entity->velocity, velocity);
		}
		VectorMA(velocity, speed, way, velocity);

		// its flight begins again where it is: the time of the last bounce is
		// the life it had there, which is now
		if (still)
		{
			entity->moveTime = (float)(fx.time - entity->startTime) * 0.001f;
		}
		else
		{
			entity->moveTime += entity->lastLife;
		}
		VectorCopy(place, entity->origin);
		VectorCopy(place, entity->lastOrigin);
		VectorCopy(velocity, entity->velocity);
		entity->flags &= ~(FX_ENT_STATIONARY | FX_ENT_ONFLOOR);
		entity->lastFloor = 0;
		entity->traceTime = 0;
		entity->lastLife = 0;

		// it flies again, so it is not to go away while it does
		lerp = (float)(fx.time - entity->startTime) * entity->lifeScale;
		if (lerp < 1.0f && (1.0f - lerp) / entity->lifeScale < (float)FX_GIBS_KICK_LIFE)
		{
			entity->lifeScale = (1.0f - lerp) / (float)FX_GIBS_KICK_LIFE;
		}

		// it turns again, by its new speed, and bleeds from its next landing on.
		// Where it lay the turn had ended, so it comes from the rate by the speed
		if (!VectorCompare(entity->turnRate, vec3_origin))
		{
			VectorScale(entity->turnRate, VectorLength(velocity), entity->turn);
		}
		entity->bounces = 0;
	}
}

// ===== the vibrate command =====

void FX_Vibrate(const vec3_t position, float strength)
{
	int i = fx.vibrate.used;

	if (i < FX_VIBRATE_QUEUE)
	{
		fx.vibrate.used++;
		VectorCopy(position, fx.vibrate.queue[i].origin);
		fx.vibrate.queue[i].strength = strength;
	}
}

// what one source does to the eye: weaker with the distance, and what is
// left of the shake it gave before
static void FX_DoVibrate(const vec3_t origin, const vec3_t position, float strength)
{
	vec3_t dist;
	float magnitude;
	float oldMagnitude;
	int time;

	VectorSubtract(origin, position, dist);

	magnitude = 1.0f - VectorLength(dist) / 1000.0f;
	if (magnitude <= 0)
	{
		return;
	}
	magnitude = strength * magnitude * magnitude;

	if (fx.vibrate.time)
	{
		time = fx.time - fx.vibrate.time;
		if (time < 20)
		{
			time = 20;
		}
		oldMagnitude = fx.vibrate.magnitude / (time / 20.0f);
	}
	else
	{
		oldMagnitude = 0;
	}

	fx.vibrate.magnitude = magnitude + oldMagnitude;
	if (fx.vibrate.magnitude < 0)
	{
		fx.vibrate.magnitude = 0;
	}

	fx.vibrate.offset = FX_Random() * 360;
	fx.vibrate.time = fx.time;
}

void FX_VibrateView(float scale, vec3_t origin, vec3_t angles)
{
	float magnitude;
	float time;
	int i;

	if (scale <= 0)
	{
		fx.vibrate.used = 0;
		return;
	}

	for (i = 0; i < fx.vibrate.used; i++)
	{
		FX_DoVibrate(origin, fx.vibrate.queue[i].origin, fx.vibrate.queue[i].strength * scale);
	}
	fx.vibrate.used = 0;

	if (!fx.vibrate.time)
	{
		return;
	}

	time = (float)(fx.time - fx.vibrate.time) + fx.timeFraction;
	if (time < 20.0f)
	{
		time = 20.0f;
	}
	magnitude = ((fx.vibrate.magnitude > 100) ? 100.0f : fx.vibrate.magnitude) / (time / 20.0f);
	if (magnitude <= 3)
	{
		// too little left to be seen
		fx.vibrate.time = 0;
		return;
	}

	origin[2] += magnitude * 0.3f * (float)sin(1.4 * (fx.vibrate.offset + (float)sqrt(time)));
	angles[ROLL] += magnitude * (float)(0.1 * sin(0.1 * (fx.vibrate.offset + (float)sqrt(time))) - 0.05);
}

// ===== the frame =====

void FX_Reset(void)
{
	memset(fx.activeHash, 0, sizeof(fx.activeHash));
	fx.entityActive = NULL;
	fx.entityNew = NULL;
	fx.entityLive = 0;
	fx.vibrate.time = 0;
	fx.vibrate.used = 0;

	// one free block, closed by the last word
	fxArena.words[0] = (FX_ARENA_WORDS - 1) * (int)sizeof(fxWord_t);
	fxArena.words[FX_ARENA_WORDS - 1] = 0;
	fx.allocSearch = fxArena.words;
}

void FX_FrameBegin(int time)
{
	if (!FX_Enabled())
	{
		// switched off: what is still alive goes
		FX_Reset();
		fx.frameOpen = qfalse;
		fx.frameRun = qfalse;
		fx.time = time;
		fx.oldTime = time;
		return;
	}

	if (time < fx.oldTime)
	{
		// the demo was wound back: nothing is where it was
		FX_Reset();
	}

	fx.time = time;
	fx.oldTime = time;
	// the scripts throw the same dice for the same frame
	fx.seed = time;
	fx.frameOpen = qtrue;
	fx.frameRun = qfalse;
	fx.last.entityCount = 0;
	fx.last.activeCount = 0;
	fx.last.entitySize = 0;
	fx.last.activeSize = 0;

	FX_CvarUpdate();
}

void FX_FrameRun(void)
{
	fxHandle_t handle;

	if (!fx.frameOpen)
	{
		return;
	}
	fx.frameRun = qtrue;

	// what lives already
	FX_RunEntities(&fx.entityActive);

	// fxFire from the console
	handle = fx.fire;
	if (handle)
	{
		fx.fire = 0;
		FX_Run(handle, &fx.fireParent, NULL);
	}
}

void FX_FrameEnd(void)
{
	int loops;
	int i;

	if (!fx.frameOpen)
	{
		return;
	}
	fx.frameOpen = qfalse;

	if (fx.frameRun)
	{
		// what was born this frame, a few passes for what that gives birth to
		for (loops = 0; loops < 5 && fx.entityNew; loops++)
		{
			fxEntity_t* newEntities = fx.entityNew;
			fxEntity_t* lastEntity;

			fx.entityNew = NULL;
			lastEntity = FX_RunEntities(&newEntities);
			if (lastEntity)
			{
				lastEntity->next = fx.entityActive;
				fx.entityActive = newEntities;
			}
		}
	}
	else
	{
		// there was no scene this frame: what the hooks made has nowhere to go
		FX_KillList(fx.entityNew);
		fx.entityNew = NULL;
	}

	// the per-key state nobody used this frame, but for an interval that waits
	// for a script that does not come every frame
	for (i = 0; i < FX_ACTIVE_HASH_SIZE; i++)
	{
		fxActive_t** list = &fx.activeHash[i];

		while (list[0])
		{
			fxActive_t* active = list[0];

			if (active->beenUsed)
			{
				active->beenUsed = qfalse;
				active->idle = qfalse;
			}
			else if (active->until > fx.time)
			{
				active->idle = qtrue;
			}
			else
			{
				list[0] = active->next;
				FX_Free(active);
				continue;
			}

			if (!active->next)
			{
				break;
			}
			list = &active->next;
		}
	}

	if (fx.polys)
	{
		CG_PolyBatchFlush();
		fx.polys = qfalse;
	}
}

// ===== what the cgame calls =====

qboolean FX_Active(fxHandle_t handle)
{
	return (FX_Enabled() && FX_ScriptCode(handle) != NULL) ? qtrue : qfalse;
}

void FX_Run(fxHandle_t handle, const fxParent_t* parent, const void* key)
{
	static const fxColor_t white = {255, 255, 255, 255};
	static fxParent_t noParent;
	fxRun_t run;
	const fxWord_t* code;
	unsigned int flags;

	if (!fx.frameOpen || handle <= 0 || handle > FX_MAX_SCRIPTS)
	{
		return;
	}
	code = FX_ScriptCode(handle);
	if (!code)
	{
		return;
	}
	if (!parent)
	{
		parent = &noParent;
	}
	flags = (unsigned int)parent->flags;

	memset(&run, 0, sizeof(run));

	VectorCopy(parent->origin, run.origin);
	if (flags & FXP_VELOCITY)
	{
		VectorCopy(parent->velocity, run.velocity);
	}
	if (flags & FXP_DIR)
	{
		VectorCopy(parent->dir, run.dir);
	}
	if (flags & FXP_ANGLES)
	{
		VectorCopy(parent->angles, run.angles);
		run.rotate = parent->angles[ROLL];
	}
	if (flags & FXP_AXIS)
	{
		int i;

		for (i = 0; i < 3; i++)
		{
			VectorCopy(parent->axis[i], run.axis[i]);
		}
	}
	if (flags & FXP_COLOR)
	{
		memcpy(run.color, parent->color, sizeof(run.color));
	}
	else
	{
		memcpy(run.color, white, sizeof(run.color));
	}
	run.shader = (flags & FXP_SHADER) ? parent->shader : 0;
	run.model = (flags & FXP_MODEL) ? parent->model : 0;
	run.size = (flags & FXP_SIZE) ? parent->size : 1.0f;
	run.width = (flags & FXP_WIDTH) ? parent->width : 1.0f;

	// by value: what the caller gave may lie on a stack that is gone tomorrow
	run.parent = *parent;
	run.shaderTime = 0;
	run.key = FX_Key(key);
	run.stackUsed = 0;
	run.entity = NULL;

	fx.stop = qfalse;
	FX_RunCode(&run, code);
}
