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
// fx_local.h -- private fx definitions

#ifndef FX_LOCAL_H
#define FX_LOCAL_H

#include "fx_types.h"

#ifdef __cplusplus
extern "C" {
#endif

// ===== limits =====
#define FX_MAX_SCRIPTS          256     // scripts with a name
#define FX_MAX_NAME             64
#define FX_MAX_TOKEN            256

// the compiled scripts: two pools, a reload compiles into the one not in use
#define FX_SCRIPT_POOL_WORDS    (256 * 1024 / 4)
#define FX_MAX_SCRIPT_CODE      (32 * 1024)      // one script
#define FX_TEXT_BYTES           (128 * 1024)     // the source of every script
#define FX_FILE_BYTES           (128 * 1024)     // one script file as read

#define FX_ARENA_WORDS          (2 * 1024 * 1024 / 4)    // particles and per-key state
#define FX_ALIGN                8       // of every block of the arena
#define FX_MAX_ENTITIES         1024    // particles alive at once, whatever the scripts make
#define FX_OFF_SURFACE          0.125f  // the hair the engine leaves between where a trace ends and what it hit

#define FX_ACTIVE_HASH_SHIFT    5
#define FX_ACTIVE_HASH_SIZE     (1 << FX_ACTIVE_HASH_SHIFT)
#define FX_ACTIVE_HASH_MASK     (FX_ACTIVE_HASH_SIZE - 1)

#define FX_STACK_SIZE           128     // floats a script can push and pop
#define FX_EMIT_MASK_WORDS      16      // what an emitter hands to its particles

#define FX_MAX_CVARS            32      // the cvars the scripts read by name
#define FX_MAX_CVAR_NAME        64

#define FX_MAX_BLOCK_DEPTH      32      // braces inside braces
#define FX_PARSE_STATES         4       // a script compiled from inside another one's compile
#define FX_MATH_NODES           128     // pieces of one math expression
#define FX_MATH_LINE_BYTES      512     // the text of one math expression
#define FX_MAX_LIST             256     // entries of a list

#define FX_MAX_REPEAT           4096
#define FX_MAX_STEPS            4096    // interval catch-ups, or distance steps, in one frame
#define FX_MAX_RUN_DEPTH        16      // scripts called from scripts
#define FX_MAX_MATH_DEPTH       (FX_MATH_NODES * 2 + 8)

#define FX_VIBRATE_QUEUE        32

// a compiled script is an array of these
typedef int fxWord_t;

// an emitter (a particle) with
#define FX_EMIT_TRACE       0x001   // a trace stops it
#define FX_EMIT_SINK        0x002
#define FX_EMIT_MOVE        0x004   // it moves: it has a gravity
#define FX_EMIT_IMPACT      0x020   // the first trace kills it
#define FX_EMIT_DRAG        0x040   // moveDrag: its velocity is a way it goes ever more slowly
#define FX_EMIT_TURN        0x080   // turn: it turns by the three rates, in degrees a second
#define FX_EMIT_GIB         0x100   // gib: a piece of a body, which the blast of an explosion throws

// as the pieces of a body the cgame makes itself (CG_GibsShockwave): what a
// blast throws them at, how long it makes them live, and which it leaves alone
#define FX_GIBS_KICK_SPEED      500.0f  // by the size of the piece, at the heart of the blast
#define FX_GIBS_KICK_UP        0.5f
#define FX_GIBS_KICK_LIFE      4000    // ms
#define FX_GIBS_KICK_YOUNG     100     // ms: the burst of the blast itself

#define FX_ENT_STATIONARY   0x001   // a particle that has come to rest
#define FX_ENT_DEAD         0x002
#define FX_ENT_ONFLOOR      0x004   // it bounced off what lies flat: lastFloor is where
#define FX_ENT_INSOLID      0x008   // its trace began in something solid: there it ends

// what a script reads before it writes it
#define FX_MASK_PARENT      0x00001
#define FX_MASK_ORIGIN      0x00002
#define FX_MASK_VELOCITY    0x00004
#define FX_MASK_SHADER      0x00008
#define FX_MASK_SIZE        0x00010
#define FX_MASK_ROTATE      0x00020
#define FX_MASK_COLOR       0x00040
#define FX_MASK_DIR         0x00080
#define FX_MASK_MODEL       0x00100
#define FX_MASK_AXIS        0x00200
#define FX_MASK_ANGLES      0x00400
#define FX_MASK_WIDTH       0x00800
#define FX_MASK_T0          0x01000
#define FX_MASK_T1          0x02000
#define FX_MASK_T2          0x04000
#define FX_MASK_T3          0x08000
#define FX_MASK_V0          0x10000
#define FX_MASK_V1          0x20000
#define FX_MASK_V2          0x40000
#define FX_MASK_V3          0x80000

// with a vector: the vector is the parent's
#define FX_VECTOR_PARENT    0x10000

// the decal command
#define DECAL_ALPHA         0x001   // fade the alpha instead of rgb
#define DECAL_ENERGY        0x002
#define DECAL_TEMP          0x004   // one frame

// options of the draw commands; ours, the engine never sees them
#define FX_RF_CULLNEAR      0x40000000  // cullNear: not when the eye is inside
#define FX_RF_DEPTHHACK     0x80000000  // depthHack, wallhack: drawn over the world

// the three model commands
#define FX_MODEL_DIR        0
#define FX_MODEL_ANGLES     1
#define FX_MODEL_AXIS       2

#define FX_OFS(type, member)    ((int)(intptr_t)&(((type*)0)->member))

// ===== the run: the variables a script works with =====

typedef struct fxEntity_s  fxEntity_t;

// the part between origin and lerp is what an emitter hands to its particles
typedef struct
{
	vec3_t      origin;
	vec3_t      velocity;

	float       size, rotate;
	fxColor_t   color;
	qhandle_t   shader;

	vec3_t      dir;
	float       width;
	vec3_t      angles;
	qhandle_t   model;
	vec3_t      axis[3];

	float       t0, t1, t2, t3;
	vec3_t      v0, v1, v2, v3;
	fxParent_t  parent;

	float       lerp;       // 0 to 1 over the life of a particle
	float       loop;       // 0 to 1 over a repeat
	float       life;       // seconds since the particle was born
	float       delay;      // seconds until the particle of the next emitter is born
	float       bounced;    // how often the particle bounced before now

	fxEntity_t* entity;
	int         shaderTime;
	unsigned int key;
	int         stackUsed;
	float       stackData[FX_STACK_SIZE];
} fxRun_t;

#define FX_STATE_OFS        FX_OFS(fxRun_t, size)
#define FX_STATE_BYTES      (FX_OFS(fxRun_t, lerp) - FX_STATE_OFS)
#define FX_STATE_WORDS      (FX_STATE_BYTES / 4)
// more four byte words than the part above can ever have: the size of an array
#define FX_STATE_WORDS_MAX  256

// ===== a particle =====

// what its emitter is made of; the body it runs, and the two blocks it runs
// when it hits something and when it is over, are part of it
typedef struct
{
	int         flags;
	int         size;           // bytes after the command word
	int         emitRun;        // words from here to the body, and to the two blocks below
	int         impactRun;
	int         deathRun;
	int         allocSize;      // what a particle of it takes of the arena
	float       impactSpeed;
	float       bounceFactor;
	float       sinkDelay;
	float       sinkDepth;
	float       gravity;
	float       dragStop;      // moveDrag: in how many seconds the way is covered
	float       dragFall;      // moveDrag: how far it settles over its life
	int         turn[3];      // turn: the three rates of the run, by their offset
	int         gibRate;      // gib: the number of the run that says how hard a blast throws it
	int         mask[FX_EMIT_MASK_WORDS];
} fxRunEmitter_t;

// its saved variables follow it in memory
struct fxEntity_s
{
	struct fxEntity_s* next;
	const fxRunEmitter_t* emitter;

	int         flags;
	int         startTime;
	float       traceTime;
	float       moveTime;
	float       lifeScale;
	float       lastFloor;     // where it last bounced off what lies flat, for fxStats
	vec3_t      lastOrigin;    // where it was drawn last, lastLife on its way then: where a
	float       lastLife;      // trace that began in solid is begun again

	vec3_t      origin, velocity;

	// its turn (turn), from the angles the script gave it at birth
	vec3_t      angles;
	vec3_t      turn;          // degrees a second, on each axis
	vec3_t      turnRate;      // the same by the speed it was launched at: a blast turns it again by its new speed
	float       turnTime;      // the life at which the angles were last turned on
	int         bounces;
	float       gibSpeed;      // gib: how hard a blast throws it, by its size
};

// state a command keeps from frame to frame, by key
typedef struct fxActive_s
{
	struct fxActive_s* next;
	unsigned int key1;
	unsigned int key2;
	int         beenUsed;       // run this frame
	int         until;          // an interval: how long it may go without being looked at
	int         idle;           // it was not looked at in the frame before
} fxActive_t;

typedef struct
{
	int         beenUsed;
} fxActiveOnce_t;

typedef struct
{
	int         beenUsed;
	int         nextTime;
} fxActiveInterval_t;

typedef struct
{
	int         beenUsed;
	vec3_t      lastOrigin;
	float       distance;
} fxActiveDistance_t;

// ===== what a command is made of, every member four bytes =====

typedef enum
{
	fxCmdHalt,
	fxCmdSkip,

	fxCmdEmitter,
	fxCmdKill,
	fxCmdRepeat,
	fxCmdOnce,
	fxCmdIf,
	fxCmdInterval,
	fxCmdDistance,

	fxCmdSprite,
	fxCmdBeam,
	fxCmdLight,
	fxCmdDirModel,
	fxCmdAnglesModel,
	fxCmdAxisModel,
	fxCmdQuad,
	fxCmdRings,
	fxCmdSpark,
	fxCmdDecal,

	fxCmdTrace,
	fxCmdScript,

	fxCmdColor,
	fxCmdColorList,
	fxCmdColorBlend,
	fxCmdColorHue,
	fxCmdColorScale,
	fxCmdColorMath,
	fxCmdColorFade,
	fxCmdAlphaFade,

	fxCmdShader,
	fxCmdShaderList,
	fxCmdModel,
	fxCmdModelList,
	fxCmdSound,
	fxCmdSoundList,
	fxCmdLoopSound,
	fxCmdVibrate,

	fxCmdPush,
	fxCmdPop,
	fxCmdPushParent,

	fxCmdScale,
	fxCmdCopy,
	fxCmdAdd,
	fxCmdAddScale,
	fxCmdSub,
	fxCmdSubScale,
	fxCmdRotateAround,
	fxCmdInverse,
	fxCmdNormalize,
	fxCmdPerpendicular,
	fxCmdRandom,
	fxCmdClear,
	fxCmdWobble,
	fxCmdMakeAngles,
	fxCmdValue,
	fxCmdVectorList,
	fxCmdSolid,
} fxCommand_t;

// the impact and the death block of an emitter: the size word, and what the
// block takes after it, in bytes
typedef struct
{
	int         size;
} fxRunSkip_t;

typedef struct
{
	int         size;
} fxRunRepeat_t;

typedef struct
{
	int         testCount;
	int         elseStep;
	int         size;
} fxRunIf_t;

typedef struct
{
	int         size;
} fxRunOnce_t;

typedef struct
{
	int         size;
} fxRunInterval_t;

typedef struct
{
	int         size;
} fxRunDistance_t;

typedef struct
{
	float       strength;
} fxRunVibrate_t;

typedef struct
{
	fxColor_t   value;
} fxRunColor_t;

typedef struct
{
	unsigned int count;
} fxRunColorList_t;

typedef struct
{
	unsigned int count;
} fxRunColorBlend_t;

typedef struct
{
	float       delay;
	float       scale;
} fxRunColorFade_t;

typedef struct
{
	unsigned int index;
} fxRunColorMath_t;

typedef struct
{
	float       delay;
	float       scale;
} fxRunAlphaFade_t;

typedef struct
{
	qhandle_t   shader;
} fxRunShader_t;

typedef struct
{
	unsigned int count;
} fxRunShaderList_t;

typedef struct
{
	qhandle_t   model;
} fxRunModel_t;

typedef struct
{
	unsigned int count;
} fxRunModelList_t;

// a list of vectors, count of them, three floats each, after the math that
// picks from it
typedef struct
{
	unsigned int count;
	int         dst;
} fxRunVectorList_t;

// whether the point of the vector src is inside something solid: 1 or 0 in dst
typedef struct
{
	int         src;
	int         dst;
} fxRunSolid_t;

typedef struct
{
	int         flags;
	int         life;
} fxRunDecal_t;

typedef struct
{
	int         handle;
} fxRunScript_t;

typedef struct
{
	int         count;
	int         offset;
} fxRunPush_t;

typedef struct
{
	int         count;
	int         offset;
} fxRunPop_t;

typedef struct
{
	int         src;
	int         dst;
} fxRunScale_t;

typedef struct
{
	int         src;
	int         dst;
} fxRunWobble_t;

typedef struct
{
	int         src;
	int         dst;
} fxRunCopy_t;

typedef struct
{
	int         src;
	int         dst;
} fxRunMakeAngles_t;

typedef struct
{
	int         dst;
} fxRunClear_t;

typedef struct
{
	int         src;
	int         dst;
} fxRunInverse_t;

typedef struct
{
	int         src;
	int         dst;
} fxRunNormalize_t;

typedef struct
{
	int         src;
	int         dst;
} fxRunPerpendicular_t;

typedef struct
{
	int         src1;
	int         src2;
	int         dst;
} fxRunAdd_t;

typedef struct
{
	int         src;
	int         scale;
	int         dst;
} fxRunAddScale_t;

typedef struct
{
	int         src;
	int         dir;
	int         dst;
} fxRunRotateAround_t;

typedef struct
{
	int         dst;
} fxRunRandom_t;

typedef struct
{
	int         dst;
} fxRunValue_t;

typedef struct
{
	sfxHandle_t handle;
} fxRunSound_t;

typedef struct
{
	sfxHandle_t handle;
} fxRunLoopSound_t;

typedef struct
{
	unsigned int count;
	sfxHandle_t list[1];
} fxRunSoundList_t;

// ===== math =====

// the pieces of a math expression; the leaves are followed by their one word
typedef enum
{
	FXM_CONST,      // a float
	FXM_VAR,        // a float of the run: its offset
	FXM_VECLEN,     // the length of a vector of the run: its offset
	FXM_PARENT,     // a float of the parent: its offset
	FXM_POWERUP,    // whether the parent carries a powerup: its number
	FXM_CVAR,       // a cvar: its number

	FXM_NEG,
	FXM_ADD,
	FXM_SUB,
	FXM_MUL,
	FXM_DIV,
	FXM_TEQ,        // = and ==  the same number
	FXM_TNE,        // ! and !=  the numbers differ
	FXM_LT,
	FXM_LE,
	FXM_GT,
	FXM_GE,
	FXM_AND,
	FXM_OR,

	FXM_SIN,
	FXM_COS,
	FXM_WAVE,
	FXM_SQRT,
	FXM_CEIL,
	FXM_FLOOR,
	FXM_CLIP,

	FXM_PI,
	FXM_RED,
	FXM_GREEN,
	FXM_BLUE,
	FXM_ALPHA,
	FXM_TIME,
	FXM_RAND,
	FXM_CRAND,
} fxMathOp_t;

// ===== the scripts =====

typedef struct
{
	char            name[FX_MAX_NAME];
	const char*     text;       // its source, between the braces
	int             used;       // a script of that name is in the files
	int             pool;       // the pool its code is in
	int             codeOfs;    // in words, -1 when it has no code
	int             codeLen;    // bytes
	int             readMask;
	int             failed;     // it did not compile at the last load
	int             compiled;   // the load that compiled the code it has
	int             busy;       // it is being compiled: a script may not call itself
	int             pass;       // the load that last saw it in the files
} fxScript_t;

// a cvar a script reads by name
typedef struct
{
	char        name[FX_MAX_CVAR_NAME];
	float       value;
} fxCvar_t;

// ===== all there is =====

typedef struct
{
	int         time;
	int         oldTime;
	int         warnedAt;       // 0 until the first warning: then one a second
	int         warned;         // every warning, the ones not printed too
	float       timeFraction;
	int         seed;

	int         runDepth;
	int         stop;           // a guard gave up: the script ends here
	qboolean    frameOpen;     // FX_FrameBegin ran, FX_FrameEnd did not yet
	qboolean    frameRun;      // the scene was built this frame
	qboolean    polys;         // something waits in the poly batch
	fxHandle_t  fire;          // fxFire, run when the next scene is built
	fxParent_t  fireParent;

	fxEntity_t* entityActive;
	fxEntity_t* entityNew;
	int         entityLive;     // particles alive, of FX_MAX_ENTITIES
	fxActive_t* activeHash[FX_ACTIVE_HASH_SIZE];
	fxWord_t*   allocSearch;

	struct
	{
		int     entityCount, activeCount;
		int     entitySize, activeSize;
	} last;

	struct
	{
		int     used, time;
		float   offset, magnitude;
		struct
		{
			vec3_t origin;
			float   strength;
		} queue[FX_VIBRATE_QUEUE];
	} vibrate;

	// what became of the particles that trace, since the last fxStats
	struct
	{
		int     born;           // particles with a trace
		int     rest;           // came to lie still
		int     buried;         // a trace of theirs began in something solid
		int     inflight;       // their life was over before any of that
		int     through;        // under where they had bounced, after that bounce
		int     bornAny;        // every particle born, drops and puffs included
	} stats;
} fxMain_t;

extern fxMain_t fx;

// ===== between the three files =====

// fx_run.c
const fxWord_t* FX_RunMath(fxRun_t* run, const fxWord_t* data, float* value);
int* FX_GetActive(unsigned int key1, unsigned int key2, int size);
void* FX_Alloc(int size);
int FX_BlockSize(const void* block);
void FX_Free(void* block);
void FX_Vibrate(const vec3_t position, float strength);
int FX_Rand(void);
float FX_Random(void);
int FX_CvarRef(const char* name);
void FX_CvarReset(void);
void QDECL FX_Warn(const char* fmt, ...);

// fx_render.c
void FX_RenderSprite(fxRun_t* run, int renderfx);
void FX_RenderBeam(fxRun_t* run, int renderfx);
void FX_RenderSpark(fxRun_t* run, int renderfx);
void FX_RenderRings(fxRun_t* run, int renderfx);
void FX_RenderQuad(fxRun_t* run, int renderfx);
void FX_RenderModel(fxRun_t* run, int kind, int renderfx);
void FX_RenderLight(fxRun_t* run);
void FX_RenderDecal(fxRun_t* run, int flags, int life);
void FX_RenderTrace(fxRun_t* run);
void FX_PlaySound(fxRun_t* run, sfxHandle_t sfx);
void FX_PlayLoopSound(fxRun_t* run, sfxHandle_t sfx);

// fx_parse.c
const fxWord_t* FX_ScriptCode(fxHandle_t handle);
const char* FX_ScriptName(fxHandle_t handle);
void FX_LoadScripts(void);

#ifdef __cplusplus
}
#endif

#endif
