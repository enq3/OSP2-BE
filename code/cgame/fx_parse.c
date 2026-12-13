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
// fx_parse.c -- loads the script files and compiles the scripts to bytecode
// Ported from the client/fx_parse.c of q3mme.

#include "cg_local.h"
#include "fx.h"
#include "fx_local.h"

// The files, in the order they are read: a later definition of a name
// replaces an earlier one. The cgame cannot list a folder, so they are named.
static const char* const fxFiles[] =
{
	"scripts/fx_weapons.fx",
	"scripts/fx_player.fx",
};

#define FX_FILE_COUNT  ((int)(sizeof(fxFiles) / sizeof(fxFiles[0])))

// the compiled code: the pool in use, and the one a reload compiles into
static fxWord_t fxScriptPool[2][FX_SCRIPT_POOL_WORDS];
static int fxPoolUsed[2];
static int fxActivePool;

// the source of every script
static char fxText[FX_TEXT_BYTES];
static int fxTextUsed;

// one file as it was read
static char fxFileBuffer[FX_FILE_BYTES];

static fxScript_t fxScripts[FX_MAX_SCRIPTS];
static int fxScriptCount;           // slots ever used: a free one is used again
static int fxLoadPass;

// ===== reading =====

typedef struct
{
	const char*         last;       // where the last token began: it can be given back
	const char*         text;       // the next character
	const char*         name;       // the script, for the messages
	const char*         start;      // where the script begins, to count its lines
	const char*         line;       // where the current line begins
	char                token[FX_MAX_TOKEN];
	fxRunEmitter_t*     emitter;    // the one whose body is being read, NULL outside one
	int                 loopDepth;
	int                 blockDepth;
	unsigned int        readMask;
	unsigned int        writeMask;
	unsigned int        vectorMask; // the vector that was read last
	fxWord_t*           out;
	fxWord_t*           end;
} fxParse_t;

// A script is compiled from inside another one's compile when that one calls
// it: one state for each level.
static fxParse_t fxParseStates[FX_PARSE_STATES];
static int fxParseBusy[FX_PARSE_STATES];

static qboolean QDECL FX_ParseError(fxParse_t* parse, const char* fmt, ...);
static qboolean FX_ParseBlock(fxParse_t* parse);
static qboolean FX_ParseMath(fxParse_t* parse);

// ===== messages =====

static qboolean QDECL FX_ParseError(fxParse_t* parse, const char* fmt, ...)
{
	va_list     argptr;
	char        message[192];
	char        line[80];
	const char* p;
	int         lineNumber;
	int         i;

	// the line the parser is on
	lineNumber = 1;
	for (p = parse->start; p && p < parse->line; p++)
	{
		if (*p == '\n')
		{
			lineNumber++;
		}
	}
	i = 0;
	if (parse->line)
	{
		for (; i < (int)sizeof(line) - 1 && parse->line[i] && parse->line[i] != '\n'; i++)
		{
			line[i] = parse->line[i];
		}
	}
	line[i] = 0;

	va_start(argptr, fmt);
	vsnprintf(message, sizeof(message), fmt, argptr);
	va_end(argptr);

	CG_Printf(S_COLOR_YELLOW "fx: %s, line %d of '%s': %s\n", message, lineNumber, parse->name, line);
	return qfalse;
}

// ===== into the code =====

// four bytes at a time
static qboolean FX_OutBytes(fxParse_t* parse, const void* data, int bytes)
{
	if (parse->out + bytes / 4 > parse->end)
	{
		return FX_ParseError(parse, "the script is too big, %d bytes at most", FX_MAX_SCRIPT_CODE);
	}
	memcpy(parse->out, data, bytes);
	parse->out += bytes / 4;
	return qtrue;
}

static qboolean FX_OutInt(fxParse_t* parse, int value)
{
	return FX_OutBytes(parse, &value, sizeof(value));
}

static qboolean FX_OutFloat(fxParse_t* parse, float value)
{
	return FX_OutBytes(parse, &value, sizeof(value));
}

// a command word
static qboolean FX_OutCmd(fxParse_t* parse, int cmd)
{
	return FX_OutInt(parse, cmd);
}

// room for the data of a command, zeroed: it is filled in as the command goes on
static void* FX_OutZero(fxParse_t* parse, int bytes)
{
	void* data = parse->out;

	if (parse->out + bytes / 4 > parse->end)
	{
		FX_ParseError(parse, "the script is too big, %d bytes at most", FX_MAX_SCRIPT_CODE);
		return NULL;
	}
	memset(parse->out, 0, bytes);
	parse->out += bytes / 4;
	return data;
}

// ===== tokens =====

#define FX_SEPARATOR(c)   ((c) == ' ' || (c) == '\n' || (c) == '\t' || (c) == '\r')

// The next token, with its quotes taken off. Without skipLine the token ends
// with the line, and nothing is read over its end.
static qboolean FX_ParseToken(fxParse_t* parse, qboolean skipLine)
{
	const char* p = parse->text;
	char* token = parse->token;
	qboolean haveQuote = qfalse;
	int tokenLength = 0;

	if (!parse->line)
	{
		parse->line = p;
	}
	parse->last = p;

	while (1)
	{
		if (tokenLength >= FX_MAX_TOKEN - 1)
		{
			token[tokenLength] = 0;
			return FX_ParseError(parse, "the token %s is too long", token);
		}

		if (haveQuote)
		{
			if (*p == '\n' || *p == '\r' || !*p)
			{
				return FX_ParseError(parse, "the closing quote of %s is missing", token);
			}
			if (*p == '"')
			{
				if (p[1] && !FX_SEPARATOR(p[1]))
				{
					return FX_ParseError(parse, "a character follows the closing quote of %s", token);
				}
				haveQuote = qfalse;
				p++;
				break;
			}
			token[tokenLength++] = *p;
		}
		else if (tokenLength)
		{
			if (FX_SEPARATOR(*p) || !*p)
			{
				break;
			}
			token[tokenLength++] = *p;
		}
		else if (!*p)
		{
			break;
		}
		else if (*p == '"')
		{
			haveQuote = qtrue;
		}
		else if (FX_SEPARATOR(*p))
		{
			if (*p == '\n' || *p == '\r')
			{
				if (!skipLine)
				{
					break;
				}
				parse->line = p + 1;
				parse->last = NULL;
			}
		}
		else
		{
			token[tokenLength++] = *p;
		}
		p++;
	}

	parse->text = p;
	token[tokenLength] = 0;
	return (tokenLength != 0) ? qtrue : qfalse;
}

// the token that was just read is not ours
static qboolean FX_ParseReverse(fxParse_t* parse)
{
	if (!parse->last)
	{
		return FX_ParseError(parse, "the last token cannot be given back");
	}
	parse->text = parse->last;
	return qtrue;
}

static qboolean FX_ParseWord(fxParse_t* parse, const char* what)
{
	if (!FX_ParseToken(parse, qfalse))
	{
		return FX_ParseError(parse, "the %s is missing", what);
	}
	return qtrue;
}

static qboolean FX_ParseCompare(fxParse_t* parse, const char* compare)
{
	if (!FX_ParseWord(parse, compare))
	{
		return qfalse;
	}
	if (Q_stricmp(parse->token, compare))
	{
		return FX_ParseError(parse, "%s was read where %s should be", parse->token, compare);
	}
	return qtrue;
}

// the token is digits, with at most one point
static qboolean FX_ValidNumber(fxParse_t* parse)
{
	const char* c;
	int         digits = 0;
	int         dots = 0;

	for (c = parse->token; *c; c++)
	{
		if (*c >= '0' && *c <= '9')
		{
			digits++;
		}
		else if (*c == '.')
		{
			dots++;
		}
		else
		{
			return FX_ParseError(parse, "%c is not allowed in the number %s", *c, parse->token);
		}
	}
	if (!digits)
	{
		return FX_ParseError(parse, "%s is not a number", parse->token);
	}
	if (dots > 1)
	{
		return FX_ParseError(parse, "%s has two points", parse->token);
	}
	return qtrue;
}

static qboolean FX_ParseFloatToken(fxParse_t* parse, float* value)
{
	if (!FX_ParseToken(parse, qfalse))
	{
		return FX_ParseError(parse, "a number is missing");
	}
	if (!FX_ValidNumber(parse))
	{
		return qfalse;
	}
	*value = (float)atof(parse->token);
	return qtrue;
}

// ===== the names =====

// one part of a vector with its number: origin0, velocity2
static qboolean FX_MatchPart(const char* name, const char* base, int baseOfs, int* offset)
{
	int length = (int)strlen(base);

	if (Q_stricmpn(name, base, length))
	{
		return qfalse;
	}
	if (name[length] < '0' || name[length] > '2' || name[length + 1])
	{
		return qfalse;
	}
	*offset = baseOfs + (name[length] - '0') * (int)sizeof(float);
	return qtrue;
}

// a single number a script can name
static qboolean FX_MatchFloat(const char* name, int* offset, unsigned int* mask)
{
	if (FX_MatchPart(name, "origin", FX_OFS(fxRun_t, origin), offset))
	{
		*mask = FX_MASK_ORIGIN;
	}
	else if (FX_MatchPart(name, "velocity", FX_OFS(fxRun_t, velocity), offset))
	{
		*mask = FX_MASK_VELOCITY;
	}
	else if (FX_MatchPart(name, "angles", FX_OFS(fxRun_t, angles), offset))
	{
		*mask = FX_MASK_ANGLES;
	}
	else if (FX_MatchPart(name, "dir", FX_OFS(fxRun_t, dir), offset))
	{
		*mask = FX_MASK_DIR;
	}
	else if (FX_MatchPart(name, "v0", FX_OFS(fxRun_t, v0), offset))
	{
		*mask = FX_MASK_V0;
	}
	else if (FX_MatchPart(name, "v1", FX_OFS(fxRun_t, v1), offset))
	{
		*mask = FX_MASK_V1;
	}
	else if (FX_MatchPart(name, "v2", FX_OFS(fxRun_t, v2), offset))
	{
		*mask = FX_MASK_V2;
	}
	else if (FX_MatchPart(name, "v3", FX_OFS(fxRun_t, v3), offset))
	{
		*mask = FX_MASK_V3;
	}
	else if (!Q_stricmp(name, "rotate") || !Q_stricmp(name, "angle"))
	{
		*offset = FX_OFS(fxRun_t, rotate);
		*mask = FX_MASK_ROTATE;
	}
	else if (!Q_stricmp(name, "size"))
	{
		*offset = FX_OFS(fxRun_t, size);
		*mask = FX_MASK_SIZE;
	}
	else if (!Q_stricmp(name, "width"))
	{
		*offset = FX_OFS(fxRun_t, width);
		*mask = FX_MASK_WIDTH;
	}
	else if (!Q_stricmp(name, "yaw"))
	{
		*offset = FX_OFS(fxRun_t, angles[YAW]);
		*mask = FX_MASK_ANGLES;
	}
	else if (!Q_stricmp(name, "pitch"))
	{
		*offset = FX_OFS(fxRun_t, angles[PITCH]);
		*mask = FX_MASK_ANGLES;
	}
	else if (!Q_stricmp(name, "roll"))
	{
		*offset = FX_OFS(fxRun_t, angles[ROLL]);
		*mask = FX_MASK_ANGLES;
	}
	else if (!Q_stricmp(name, "t0"))
	{
		*offset = FX_OFS(fxRun_t, t0);
		*mask = FX_MASK_T0;
	}
	else if (!Q_stricmp(name, "t1"))
	{
		*offset = FX_OFS(fxRun_t, t1);
		*mask = FX_MASK_T1;
	}
	else if (!Q_stricmp(name, "t2"))
	{
		*offset = FX_OFS(fxRun_t, t2);
		*mask = FX_MASK_T2;
	}
	else if (!Q_stricmp(name, "t3"))
	{
		*offset = FX_OFS(fxRun_t, t3);
		*mask = FX_MASK_T3;
	}
	else
	{
		return qfalse;
	}
	return qtrue;
}

// a vector a script can name: three numbers, or three of the parent's
static qboolean FX_MatchVector(const char* name, int* offset, unsigned int* mask)
{
	if (!Q_stricmp(name, "origin"))
	{
		*offset = FX_OFS(fxRun_t, origin);
		*mask = FX_MASK_ORIGIN;
	}
	else if (!Q_stricmp(name, "velocity"))
	{
		*offset = FX_OFS(fxRun_t, velocity);
		*mask = FX_MASK_VELOCITY;
	}
	else if (!Q_stricmp(name, "angles"))
	{
		*offset = FX_OFS(fxRun_t, angles);
		*mask = FX_MASK_ANGLES;
	}
	else if (!Q_stricmp(name, "dir"))
	{
		*offset = FX_OFS(fxRun_t, dir);
		*mask = FX_MASK_DIR;
	}
	else if (!Q_stricmp(name, "v0"))
	{
		*offset = FX_OFS(fxRun_t, v0);
		*mask = FX_MASK_V0;
	}
	else if (!Q_stricmp(name, "v1"))
	{
		*offset = FX_OFS(fxRun_t, v1);
		*mask = FX_MASK_V1;
	}
	else if (!Q_stricmp(name, "v2"))
	{
		*offset = FX_OFS(fxRun_t, v2);
		*mask = FX_MASK_V2;
	}
	else if (!Q_stricmp(name, "v3"))
	{
		*offset = FX_OFS(fxRun_t, v3);
		*mask = FX_MASK_V3;
	}
	else if (!Q_stricmp(name, "parentOrigin"))
	{
		*offset = FX_OFS(fxRun_t, parent.origin) | FX_VECTOR_PARENT;
		*mask = FX_MASK_PARENT;
	}
	else if (!Q_stricmp(name, "parentVelocity"))
	{
		*offset = FX_OFS(fxRun_t, parent.velocity) | FX_VECTOR_PARENT;
		*mask = FX_MASK_PARENT;
	}
	else if (!Q_stricmp(name, "parentAngles"))
	{
		*offset = FX_OFS(fxRun_t, parent.angles) | FX_VECTOR_PARENT;
		*mask = FX_MASK_PARENT;
	}
	else if (!Q_stricmp(name, "parentDir"))
	{
		*offset = FX_OFS(fxRun_t, parent.dir) | FX_VECTOR_PARENT;
		*mask = FX_MASK_PARENT;
	}
	else if (!Q_stricmp(name, "parentBlast"))
	{
		*offset = FX_OFS(fxRun_t, parent.blast) | FX_VECTOR_PARENT;
		*mask = FX_MASK_PARENT;
	}
	else
	{
		return qfalse;
	}
	return qtrue;
}

// one number of the parent
static qboolean FX_MatchParent(const char* name, int* offset)
{
	if (FX_MatchPart(name, "parentorigin", FX_OFS(fxRun_t, parent.origin), offset)
	        || FX_MatchPart(name, "parentvelocity", FX_OFS(fxRun_t, parent.velocity), offset)
	        || FX_MatchPart(name, "parentangles", FX_OFS(fxRun_t, parent.angles), offset)
	        || FX_MatchPart(name, "parentblast", FX_OFS(fxRun_t, parent.blast), offset))
	{
		return qtrue;
	}
	if (!Q_stricmp(name, "parentyaw") || !Q_stricmp(name, "parentangle"))
	{
		*offset = FX_OFS(fxRun_t, parent.angles[YAW]);
	}
	else if (!Q_stricmp(name, "parentpitch"))
	{
		*offset = FX_OFS(fxRun_t, parent.angles[PITCH]);
	}
	else if (!Q_stricmp(name, "parentroll"))
	{
		*offset = FX_OFS(fxRun_t, parent.angles[ROLL]);
	}
	else if (!Q_stricmp(name, "parentsize"))
	{
		*offset = FX_OFS(fxRun_t, parent.size);
	}
	else if (!Q_stricmp(name, "parentwidth"))
	{
		*offset = FX_OFS(fxRun_t, parent.width);
	}
	else if (!Q_stricmp(name, "parentfrozen"))
	{
		*offset = FX_OFS(fxRun_t, parent.frozen);
	}
	else if (!Q_stricmp(name, "parentweapon"))
	{
		*offset = FX_OFS(fxRun_t, parent.weapon);
	}
	else if (!Q_stricmp(name, "parentheight"))
	{
		*offset = FX_OFS(fxRun_t, parent.height);
	}
	else if (!Q_stricmp(name, "parentlying"))
	{
		*offset = FX_OFS(fxRun_t, parent.lying);
	}
	else
	{
		return qfalse;
	}
	return qtrue;
}

// what the one who caused it carries, in the math with parent in front of
// the name: parentquad is 1 or 0
static const struct
{
	const char* name;
	int         powerup;
} fxPowerupNames[] = {
	{"quad", PW_QUAD},
	{"battlesuit", PW_BATTLESUIT},
	{"haste", PW_HASTE},
	{"invis", PW_INVIS},
	{"regen", PW_REGEN},
	{"flight", PW_FLIGHT},
};

// the powerup a name stands for: -1 when it is none of them
static int FX_PowerupOf(const char* name)
{
	int i;

	for (i = 0; i < (int)(sizeof(fxPowerupNames) / sizeof(fxPowerupNames[0])); i++)
	{
		if (!Q_stricmp(name, fxPowerupNames[i].name))
		{
			return fxPowerupNames[i].powerup;
		}
	}
	return -1;
}

static void FX_ParseWrite(fxParse_t* parse, unsigned int mask)
{
	parse->writeMask |= mask;
}

// what is written first is not read
static void FX_ParseRead(fxParse_t* parse, unsigned int mask)
{
	mask &= ~parse->writeMask;
	parse->readMask |= mask;
}

// The vector that follows, if there is one: without it the vector that was
// read before is meant.
static qboolean FX_ParseVectorOptional(fxParse_t* parse, int* offset)
{
	unsigned int mask;

	if (!FX_ParseToken(parse, qfalse))
	{
		mask = parse->vectorMask;
	}
	else if (!FX_MatchVector(parse->token, offset, &mask))
	{
		mask = parse->vectorMask;
		if (!FX_ParseReverse(parse))
		{
			return qfalse;
		}
	}
	if (mask & FX_MASK_PARENT)
	{
		return FX_ParseError(parse, "a vector of the parent cannot be written");
	}
	FX_ParseWrite(parse, mask);
	return qtrue;
}

static qboolean FX_ParseVectorRead(fxParse_t* parse, int* offset)
{
	unsigned int mask;

	if (!FX_ParseToken(parse, qfalse))
	{
		return FX_ParseError(parse, "the name of a vector is missing");
	}
	if (!FX_MatchVector(parse->token, offset, &mask))
	{
		return FX_ParseError(parse, "%s is not a vector", parse->token);
	}
	parse->vectorMask = mask;
	FX_ParseRead(parse, mask);
	return qtrue;
}

static qboolean FX_ParseVectorWrite(fxParse_t* parse, int* offset)
{
	unsigned int mask;

	if (!FX_ParseToken(parse, qfalse))
	{
		return FX_ParseError(parse, "the name of the vector to write is missing");
	}
	if (!FX_MatchVector(parse->token, offset, &mask))
	{
		return FX_ParseError(parse, "%s is not a vector", parse->token);
	}
	if (mask & FX_MASK_PARENT)
	{
		return FX_ParseError(parse, "a vector of the parent cannot be written");
	}
	FX_ParseWrite(parse, mask);
	return qtrue;
}

// What goes on the stack of the run, or comes off it: a number, a vector, the
// color, the shader or the model.
static qboolean FX_ParseStackName(fxParse_t* parse, int* offset, int* count, unsigned int* mask)
{
	const char* token = parse->token;

	if (!FX_ParseWord(parse, "name of a variable"))
	{
		return qfalse;
	}

	if (FX_MatchFloat(token, offset, mask))
	{
		*count = 1;
		return qtrue;
	}
	if (FX_MatchVector(token, offset, mask))
	{
		if (*mask & FX_MASK_PARENT)
		{
			return FX_ParseError(parse, "%s is the parent's: it cannot go on the stack", token);
		}
		*count = 3;
		return qtrue;
	}
	if (!Q_stricmp(token, "color"))
	{
		*offset = FX_OFS(fxRun_t, color);
		*mask = FX_MASK_COLOR;
	}
	else if (!Q_stricmp(token, "model"))
	{
		*offset = FX_OFS(fxRun_t, model);
		*mask = FX_MASK_MODEL;
	}
	else if (!Q_stricmp(token, "shader"))
	{
		*offset = FX_OFS(fxRun_t, shader);
		*mask = FX_MASK_SHADER;
	}
	else
	{
		return FX_ParseError(parse, "%s cannot go on the stack", token);
	}
	*count = 1;
	return qtrue;
}

// something of the parent, in words of four bytes
static qboolean FX_ParseParentName(fxParse_t* parse, int* offset, int* count)
{
	const char* token = parse->token;

	if (!FX_ParseWord(parse, "name of something of the parent"))
	{
		return qfalse;
	}

	*count = 1;
	if (!Q_stricmp(token, "origin"))
	{
		*offset = FX_OFS(fxRun_t, parent.origin);
		*count = 3;
	}
	else if (!Q_stricmp(token, "velocity"))
	{
		*offset = FX_OFS(fxRun_t, parent.velocity);
		*count = 3;
	}
	else if (!Q_stricmp(token, "dir"))
	{
		*offset = FX_OFS(fxRun_t, parent.dir);
		*count = 3;
	}
	else if (!Q_stricmp(token, "angles"))
	{
		*offset = FX_OFS(fxRun_t, parent.angles);
		*count = 3;
	}
	else if (!Q_stricmp(token, "shader"))
	{
		*offset = FX_OFS(fxRun_t, parent.shader);
	}
	else if (!Q_stricmp(token, "model"))
	{
		*offset = FX_OFS(fxRun_t, parent.model);
	}
	else if (!Q_stricmp(token, "size"))
	{
		*offset = FX_OFS(fxRun_t, parent.size);
	}
	else if (!Q_stricmp(token, "width"))
	{
		*offset = FX_OFS(fxRun_t, parent.width);
	}
	else if (!Q_stricmp(token, "yaw"))
	{
		*offset = FX_OFS(fxRun_t, parent.angles[YAW]);
	}
	else if (!Q_stricmp(token, "pitch"))
	{
		*offset = FX_OFS(fxRun_t, parent.angles[PITCH]);
	}
	else if (!Q_stricmp(token, "roll") || !Q_stricmp(token, "angle"))
	{
		*offset = FX_OFS(fxRun_t, parent.angles[ROLL]);
	}
	else if (!Q_stricmp(token, "color"))
	{
		*offset = FX_OFS(fxRun_t, parent.color);
	}
	else if (!Q_stricmp(token, "color2"))
	{
		*offset = FX_OFS(fxRun_t, parent.color2);
	}
	else if (!Q_stricmp(token, "blast"))
	{
		*offset = FX_OFS(fxRun_t, parent.blast);
		*count = 3;
	}
	else if (!Q_stricmp(token, "frozen"))
	{
		*offset = FX_OFS(fxRun_t, parent.frozen);
	}
	else if (!Q_stricmp(token, "weapon"))
	{
		*offset = FX_OFS(fxRun_t, parent.weapon);
	}
	else if (!Q_stricmp(token, "height"))
	{
		*offset = FX_OFS(fxRun_t, parent.height);
	}
	else if (!Q_stricmp(token, "lying"))
	{
		*offset = FX_OFS(fxRun_t, parent.lying);
	}
	else
	{
		return FX_ParseError(parse, "the parent has no %s", token);
	}
	return qtrue;
}

// ===== lists =====

typedef qboolean (*fxListMatch_t)(fxParse_t* parse, void* data);

// The first entry is the token that was read; the entries go one after the
// other where data points.
static qboolean FX_ParseList(fxParse_t* parse, const char* list, fxListMatch_t match,
                             void* data, int dataSize, int maxCount, int* count)
{
	const char* token = parse->token;

	if (!FX_ParseCompare(parse, "{"))
	{
		return qfalse;
	}
	*count = 0;
	while (1)
	{
		if (!FX_ParseToken(parse, qtrue))
		{
			return FX_ParseError(parse, "an entry of the %s list is missing, or its }", list);
		}
		if (!Q_stricmp(token, "}"))
		{
			break;
		}
		if (*count >= maxCount)
		{
			return FX_ParseError(parse, "the %s list has more than %d entries", list, maxCount);
		}
		if (!match(parse, (char*)data + *count * dataSize))
		{
			return qfalse;
		}
		(*count)++;
	}
	if (!*count)
	{
		return FX_ParseError(parse, "the %s list is empty", list);
	}
	return qtrue;
}

// red, green and blue from 0 to 1; the alpha stays whole
static qboolean FX_MatchColor(fxParse_t* parse, void* data)
{
	byte* color = (byte*)data;
	float f;
	int i;

	for (i = 0; i < 3; i++)
	{
		if (!i)
		{
			if (!FX_ValidNumber(parse))
			{
				return qfalse;
			}
			f = (float)atof(parse->token);
		}
		else if (!FX_ParseFloatToken(parse, &f))
		{
			return qfalse;
		}
		if (f < 0)
		{
			f = 0;
		}
		else if (f > 1)
		{
			f = 1;
		}
		color[i] = (byte)(f * 255);
	}
	color[3] = 255;
	return qtrue;
}

static qboolean FX_MatchShader(fxParse_t* parse, void* data)
{
	qhandle_t shader = trap_R_RegisterShader(parse->token);

	if (!shader)
	{
		return FX_ParseError(parse, "there is no shader %s", parse->token);
	}
	*(qhandle_t*)data = shader;
	return qtrue;
}

static qboolean FX_MatchModel(fxParse_t* parse, void* data)
{
	qhandle_t model = trap_R_RegisterModel(parse->token);

	if (!model)
	{
		return FX_ParseError(parse, "there is no model %s", parse->token);
	}
	*(qhandle_t*)data = model;
	return qtrue;
}

static qboolean FX_MatchSound(fxParse_t* parse, void* data)
{
	sfxHandle_t sound = trap_S_RegisterSound(parse->token, qfalse);

	if (!sound)
	{
		return FX_ParseError(parse, "there is no sound %s", parse->token);
	}
	*(sfxHandle_t*)data = sound;
	return qtrue;
}

// A command with a list: the count, the expression that picks from the list
// when there is one, and the list itself.
static qboolean FX_ParseListCommand(fxParse_t* parse, int cmd, const char* list,
                                    fxListMatch_t match, qboolean withMath)
{
	fxWord_t* countPos;
	int count;
	int room;

	if (!FX_OutCmd(parse, cmd))
	{
		return qfalse;
	}
	countPos = parse->out;
	if (!FX_OutInt(parse, 0))
	{
		return qfalse;
	}
	if (withMath && !FX_ParseMath(parse))
	{
		return qfalse;
	}

	room = (int)(parse->end - parse->out);
	if (room > FX_MAX_LIST)
	{
		room = FX_MAX_LIST;
	}
	if (!FX_ParseList(parse, list, match, parse->out, 4, room, &count))
	{
		return qfalse;
	}
	*countPos = count;
	parse->out += count;
	return qtrue;
}

// ===== math =====

// How an operator is written, and how tight it binds: the higher the tighter.
// Everything binds from left to right: a - b - c is (a - b) - c.
// Unlike q3mme, == and != compare the numbers themselves, as = and ! do.
typedef struct
{
	const char* symbol;
	int         op;
	int         prec;
} fxMathOperator_t;

static const fxMathOperator_t fxMathOperators[] =
{
	{"<=", FXM_LE, 1}, {">=", FXM_GE, 1}, {"==", FXM_TEQ, 1}, {"!=", FXM_TNE, 1},
	{"&&", FXM_AND, 1}, {"||", FXM_OR, 1},
	{"<", FXM_LT, 1}, {">", FXM_GT, 1}, {"=", FXM_TEQ, 1}, {"!", FXM_TNE, 1},
	{"&", FXM_AND, 1}, {"|", FXM_OR, 1},
	{"+", FXM_ADD, 2}, {"-", FXM_SUB, 2},
	{"*", FXM_MUL, 3}, {"/", FXM_DIV, 3},
};

#define FX_OPERATOR_COUNT   ((int)(sizeof(fxMathOperators) / sizeof(fxMathOperators[0])))

// a piece of an expression while it is read
typedef struct
{
	int         op;            // fxMathOp_t
	int         left;          // nodes, -1 when there is none
	int         right;
	int         a;             // an offset, or the number of a cvar
	float       value;
} fxMathNode_t;

static fxMathNode_t fxMathNodes[FX_MATH_NODES];
static int fxMathNodeCount;
static char fxMathLine[FX_MATH_LINE_BYTES];

static int FX_MathUnary(fxParse_t* parse, const char** text, int depth);
static int FX_MathExpr(fxParse_t* parse, const char** text, int minPrec, int depth);

static int FX_MathNode(int op, int left, int right)
{
	int index = fxMathNodeCount;

	if (index >= FX_MATH_NODES)
	{
		return -1;
	}
	fxMathNodes[index].op = op;
	fxMathNodes[index].left = left;
	fxMathNodes[index].right = right;
	// a leaf keeps its offset, or its cvar, where a node keeps its left side
	fxMathNodes[index].a = left;
	fxMathNodes[index].value = 0.0f;
	fxMathNodeCount++;
	return index;
}

static void FX_MathSpaces(const char** text)
{
	while (**text == ' ' || **text == '\t')
	{
		(*text)++;
	}
}

// the operator the text begins with, if it is one
static const fxMathOperator_t* FX_MathOperator(const char* text)
{
	int i;

	for (i = 0; i < FX_OPERATOR_COUNT; i++)
	{
		if (!Q_stricmpn(text, fxMathOperators[i].symbol, (int)strlen(fxMathOperators[i].symbol)))
		{
			return &fxMathOperators[i];
		}
	}
	return NULL;
}

// what ends a word: the blanks, and everything that is an operator or a brace
static qboolean FX_MathEnds(char c)
{
	return (c == ' ' || c == '\t' || c == '\n' || c == '\r' || !c || c == '(' || c == ')'
	        || c == '+' || c == '-' || c == '*' || c == '/' || c == '<' || c == '>'
	        || c == '=' || c == '!' || c == '&' || c == '|') ? qtrue : qfalse;
}

// A cvar read by name: it may not exist yet. A misspelled variable would be
// one too, so only a name with an underscore counts, or one that is there.
static qboolean FX_IsCvarName(const char* word)
{
	char        buffer[32];
	int         i;
	qboolean    underscore = qfalse;

	if (!((word[0] >= 'a' && word[0] <= 'z') || (word[0] >= 'A' && word[0] <= 'Z')))
	{
		return qfalse;
	}
	for (i = 0; word[i]; i++)
	{
		if (word[i] == '_')
		{
			underscore = qtrue;
		}
		else if (!((word[i] >= 'a' && word[i] <= 'z') || (word[i] >= 'A' && word[i] <= 'Z')
		           || (word[i] >= '0' && word[i] <= '9')))
		{
			return qfalse;
		}
	}
	if (underscore)
	{
		return qtrue;
	}

	trap_Cvar_VariableStringBuffer(word, buffer, sizeof(buffer));
	return (buffer[0] != 0) ? qtrue : qfalse;
}

// one word: a number, a function, a constant, a variable, a cvar
static int FX_MathWord(fxParse_t* parse, const char** text, int depth)
{
	char        word[FX_MAX_TOKEN];
	int         length = 0;
	int         digits = 0;
	int         isNumber = qtrue;
	int         op = -1;
	int         offset;
	int         powerup;
	int         ref;
	unsigned int mask;
	int         i;

	while (!FX_MathEnds(**text))
	{
		if (length >= FX_MAX_TOKEN - 1)
		{
			FX_ParseError(parse, "the word in the math is too long");
			return -1;
		}
		word[length++] = *(*text)++;
	}
	if (!length)
	{
		FX_ParseError(parse, "a value is missing in the math");
		return -1;
	}
	word[length] = 0;

	for (i = 0; i < length; i++)
	{
		if (word[i] >= '0' && word[i] <= '9')
		{
			digits++;
		}
		else if (word[i] != '.')
		{
			isNumber = qfalse;
		}
	}

	if (isNumber)
	{
		if (!digits)
		{
			FX_ParseError(parse, "%s is not a number", word);
			return -1;
		}
		offset = FX_MathNode(FXM_CONST, -1, -1);
		if (offset >= 0)
		{
			fxMathNodes[offset].value = (float)atof(word);
		}
		return offset;
	}

	// a function: in braces, or the one value that follows
	if (!Q_stricmp(word, "sin"))
	{
		op = FXM_SIN;
	}
	else if (!Q_stricmp(word, "cos"))
	{
		op = FXM_COS;
	}
	else if (!Q_stricmp(word, "wave"))
	{
		op = FXM_WAVE;
	}
	else if (!Q_stricmp(word, "sqrt"))
	{
		op = FXM_SQRT;
	}
	else if (!Q_stricmp(word, "ceil"))
	{
		op = FXM_CEIL;
	}
	else if (!Q_stricmp(word, "floor"))
	{
		op = FXM_FLOOR;
	}
	else if (!Q_stricmp(word, "clip"))
	{
		op = FXM_CLIP;
	}
	if (op >= 0)
	{
		int argument;

		FX_MathSpaces(text);
		argument = FX_MathUnary(parse, text, depth + 1);
		if (argument < 0)
		{
			return -1;
		}
		return FX_MathNode(op, argument, -1);
	}

	if (!Q_stricmp(word, "pi"))
	{
		return FX_MathNode(FXM_PI, -1, -1);
	}
	if (!Q_stricmp(word, "rand") || !Q_stricmp(word, "rnd"))
	{
		return FX_MathNode(FXM_RAND, -1, -1);
	}
	if (!Q_stricmp(word, "crand"))
	{
		return FX_MathNode(FXM_CRAND, -1, -1);
	}
	if (!Q_stricmp(word, "time"))
	{
		return FX_MathNode(FXM_TIME, -1, -1);
	}
	if (!Q_stricmp(word, "red"))
	{
		parse->readMask |= FX_MASK_COLOR;
		return FX_MathNode(FXM_RED, -1, -1);
	}
	if (!Q_stricmp(word, "green"))
	{
		parse->readMask |= FX_MASK_COLOR;
		return FX_MathNode(FXM_GREEN, -1, -1);
	}
	if (!Q_stricmp(word, "blue"))
	{
		parse->readMask |= FX_MASK_COLOR;
		return FX_MathNode(FXM_BLUE, -1, -1);
	}
	if (!Q_stricmp(word, "alpha"))
	{
		parse->readMask |= FX_MASK_COLOR;
		return FX_MathNode(FXM_ALPHA, -1, -1);
	}

	// the life is that of a particle, the loop that of a block that repeats
	if (!Q_stricmp(word, "life"))
	{
		if (!parse->emitter)
		{
			FX_ParseError(parse, "life is only for a particle, inside an emitter");
			return -1;
		}
		return FX_MathNode(FXM_VAR, FX_OFS(fxRun_t, life), -1);
	}
	if (!Q_stricmp(word, "lerp"))
	{
		if (!parse->emitter)
		{
			FX_ParseError(parse, "lerp is only for a particle, inside an emitter");
			return -1;
		}
		return FX_MathNode(FXM_VAR, FX_OFS(fxRun_t, lerp), -1);
	}
	if (!Q_stricmp(word, "loop"))
	{
		if (parse->loopDepth <= 0)
		{
			FX_ParseError(parse, "loop is only for a repeat, an interval or a distance");
			return -1;
		}
		return FX_MathNode(FXM_VAR, FX_OFS(fxRun_t, loop), -1);
	}
	// how often a particle bounced is the particle's own; in the block of an
	// impact it is how often it bounced before that one
	if (!Q_stricmp(word, "bounced"))
	{
		if (!parse->emitter)
		{
			FX_ParseError(parse, "bounced is only for a particle, inside an emitter");
			return -1;
		}
		return FX_MathNode(FXM_VAR, FX_OFS(fxRun_t, bounced), -1);
	}

	if (FX_MatchFloat(word, &offset, &mask))
	{
		parse->readMask |= mask;
		return FX_MathNode(FXM_VAR, offset, -1);
	}
	if (FX_MatchVector(word, &offset, &mask))
	{
		// a vector in the math is its length
		parse->readMask |= mask;
		return FX_MathNode(FXM_VECLEN, offset, -1);
	}
	if (FX_MatchParent(word, &offset))
	{
		parse->readMask |= FX_MASK_PARENT;
		return FX_MathNode(FXM_PARENT, offset, -1);
	}
	if (!Q_stricmpn(word, "parent", 6) && (powerup = FX_PowerupOf(word + 6)) >= 0)
	{
		parse->readMask |= FX_MASK_PARENT;
		return FX_MathNode(FXM_POWERUP, powerup, -1);
	}

	if (FX_IsCvarName(word))
	{
		ref = FX_CvarRef(word);
		if (ref < 0)
		{
			FX_ParseError(parse, "the scripts read more than %d cvars", FX_MAX_CVARS);
			return -1;
		}
		return FX_MathNode(FXM_CVAR, ref, -1);
	}

	FX_ParseError(parse, "%s is not known in the math", word);
	return -1;
}

// a value with its signs, or a whole expression in braces
static int FX_MathUnary(fxParse_t* parse, const char** text, int depth)
{
	int operand;

	if (depth > FX_MATH_NODES)
	{
		FX_ParseError(parse, "the math is nested too deep");
		return -1;
	}

	FX_MathSpaces(text);
	if (**text == '-')
	{
		(*text)++;
		operand = FX_MathUnary(parse, text, depth + 1);
		if (operand < 0)
		{
			return -1;
		}
		return FX_MathNode(FXM_NEG, operand, -1);
	}
	if (**text == '+')
	{
		(*text)++;
		return FX_MathUnary(parse, text, depth + 1);
	}
	if (**text == '(')
	{
		(*text)++;
		operand = FX_MathExpr(parse, text, 1, depth + 1);
		if (operand < 0)
		{
			return -1;
		}
		FX_MathSpaces(text);
		if (**text != ')')
		{
			FX_ParseError(parse, "a ) is missing in the math");
			return -1;
		}
		(*text)++;
		return operand;
	}
	return FX_MathWord(parse, text, depth);
}

// an expression, with every operator that binds at least as tight as minPrec
static int FX_MathExpr(fxParse_t* parse, const char** text, int minPrec, int depth)
{
	const fxMathOperator_t* oper;
	int left;
	int right;

	left = FX_MathUnary(parse, text, depth);
	if (left < 0)
	{
		return -1;
	}

	while (1)
	{
		FX_MathSpaces(text);
		oper = FX_MathOperator(*text);
		if (!oper || oper->prec < minPrec)
		{
			return left;
		}
		*text += strlen(oper->symbol);

		right = FX_MathExpr(parse, text, oper->prec + 1, depth + 1);
		if (right < 0)
		{
			return -1;
		}
		left = FX_MathNode(oper->op, left, right);
		if (left < 0)
		{
			FX_ParseError(parse, "the math has more than %d pieces", FX_MATH_NODES);
			return -1;
		}
	}
	return -1;
}

// the tree as the run reads it: the piece, then what belongs to it
static qboolean FX_MathEmit(fxParse_t* parse, int node)
{
	const fxMathNode_t* n = &fxMathNodes[node];

	if (!FX_OutInt(parse, n->op))
	{
		return qfalse;
	}

	switch (n->op)
	{
	case FXM_CONST:
		return FX_OutFloat(parse, n->value);

	case FXM_VAR:
	case FXM_VECLEN:
	case FXM_PARENT:
	case FXM_POWERUP:
	case FXM_CVAR:
		return FX_OutInt(parse, n->a);

	case FXM_NEG:
	case FXM_SIN:
	case FXM_COS:
	case FXM_WAVE:
	case FXM_SQRT:
	case FXM_CEIL:
	case FXM_FLOOR:
	case FXM_CLIP:
		return FX_MathEmit(parse, n->left);

	case FXM_PI:
	case FXM_RED:
	case FXM_GREEN:
	case FXM_BLUE:
	case FXM_ALPHA:
	case FXM_TIME:
	case FXM_RAND:
	case FXM_CRAND:
		return qtrue;

	default:
		if (!FX_MathEmit(parse, n->left))
		{
			return qfalse;
		}
		return FX_MathEmit(parse, n->right);
	}
}

// The rest of the line is the math, up to the brace of a block. Quotes only
// keep a token together.
static qboolean FX_ParseMath(fxParse_t* parse)
{
	const char* p = parse->text;
	const char* line = fxMathLine;
	int length = 0;
	int node;

	while (*p && *p != '\n' && *p != '\r' && *p != '{')
	{
		if (*p != '"')
		{
			if (length >= FX_MATH_LINE_BYTES - 1)
			{
				return FX_ParseError(parse, "the math is too long");
			}
			fxMathLine[length++] = *p;
		}
		p++;
	}
	fxMathLine[length] = 0;
	parse->text = p;
	parse->last = NULL;

	fxMathNodeCount = 0;
	node = FX_MathExpr(parse, &line, 1, 0);
	if (node < 0)
	{
		return qfalse;
	}
	FX_MathSpaces(&line);
	if (*line)
	{
		return FX_ParseError(parse, "%s is not expected in the math", line);
	}
	return FX_MathEmit(parse, node);
}

// ===== the options of what is drawn =====

// They end with the line. The flags of ours do nothing on what is drawn with
// polys: only an entity can be depth hacked, or skipped when the eye is near.
static qboolean FX_ParseRenderFx(fxParse_t* parse, const char* command, qboolean polys)
{
	int renderfx = RF_NOSHADOW;

	while (FX_ParseToken(parse, qfalse))
	{
		const char* token = parse->token;

		if (!Q_stricmp(token, "}"))
		{
			if (!FX_ParseReverse(parse))
			{
				return qfalse;
			}
			break;
		}
		if (!Q_stricmp(token, "firstPerson"))
		{
			renderfx |= RF_FIRST_PERSON;
		}
		else if (!Q_stricmp(token, "thirdPerson"))
		{
			renderfx |= RF_THIRD_PERSON;
		}
		else if (!Q_stricmp(token, "shadow"))
		{
			renderfx &= ~RF_NOSHADOW;
		}
		else if (!Q_stricmp(token, "cullNear") || !Q_stricmp(token, "cullRadius"))
		{
			renderfx |= FX_RF_CULLNEAR;
		}
		else if (!Q_stricmp(token, "depthHack") || !Q_stricmp(token, "wallhack"))
		{
			renderfx |= FX_RF_DEPTHHACK;
		}
		else
		{
			return FX_ParseError(parse, "%s is not an option of %s", token, command);
		}
	}

	if (polys && (renderfx & (FX_RF_DEPTHHACK | FX_RF_CULLNEAR)))
	{
		CG_Printf(S_COLOR_YELLOW "fx: in '%s': %s is drawn with polys, depthHack, wallhack and cullNear do nothing on it\n",
		          parse->name, command);
	}

	return FX_OutInt(parse, renderfx);
}

// ===== the scripts =====

static int FX_FindScript(const char* name)
{
	int i;

	for (i = 0; i < fxScriptCount; i++)
	{
		if (fxScripts[i].used && !Q_stricmp(fxScripts[i].name, name))
		{
			return i;
		}
	}
	return -1;
}

// A script is compiled into a room of its own first, and copied into the pool
// when it is done. A script called from another one is compiled while that
// one is half written: in the pool its code would have to begin where the
// caller's begins, and the caller would write the rest of its code over it.
static fxWord_t fxCompileRoom[FX_PARSE_STATES][FX_MAX_SCRIPT_CODE / 4];

// The source is compiled straight into the pool. A script that does not
// compile keeps the code it had, until the reload after this one.
static qboolean FX_CompileScript(int index)
{
	fxScript_t* script = &fxScripts[index];
	fxParse_t* parse;
	fxWord_t* code;
	int state;
	int room;

	if (script->codeOfs >= 0 && script->compiled == fxLoadPass)
	{
		// compiled in this load already, maybe from inside another script
		return qtrue;
	}
	if (script->busy)
	{
		CG_Printf(S_COLOR_YELLOW "fx: the script %s calls itself\n", script->name);
		script->failed = qtrue;
		return qfalse;
	}
	if (script->failed)
	{
		// tried in this load already: no second message
		return qfalse;
	}

	for (state = 0; state < FX_PARSE_STATES && fxParseBusy[state]; state++)
	{
	}
	if (state == FX_PARSE_STATES)
	{
		CG_Printf(S_COLOR_YELLOW "fx: more than %d scripts call each other, %s is left out\n",
		          FX_PARSE_STATES, script->name);
		script->failed = qtrue;
		return qfalse;
	}

	// what there is in the pool for it at the end: the least of what is left
	// there and of what one script may take
	room = FX_SCRIPT_POOL_WORDS - fxPoolUsed[fxActivePool];
	if (room < 64)
	{
		CG_Printf(S_COLOR_YELLOW "fx: the scripts take more than %d bytes of code, %s is left out\n",
		          FX_SCRIPT_POOL_WORDS * 4, script->name);
		script->failed = qtrue;
		return qfalse;
	}
	if (room > FX_MAX_SCRIPT_CODE / 4)
	{
		room = FX_MAX_SCRIPT_CODE / 4;
	}

	code = fxCompileRoom[state];
	fxParseBusy[state] = qtrue;
	parse = &fxParseStates[state];
	memset(parse, 0, sizeof(*parse));
	parse->text = script->text;
	parse->start = script->text;
	parse->name = script->name;
	parse->out = code;
	parse->end = code + room;

	script->busy = qtrue;
	script->failed = qtrue;
	if (FX_ParseBlock(parse) && FX_OutInt(parse, fxCmdHalt))
	{
		room = (int)(parse->out - code);
		code = &fxScriptPool[fxActivePool][fxPoolUsed[fxActivePool]];
		memcpy(code, fxCompileRoom[state], room * sizeof(fxWord_t));
		script->pool = fxActivePool;
		script->codeOfs = (int)(code - fxScriptPool[fxActivePool]);
		script->codeLen = room * 4;
		script->readMask = parse->readMask;
		script->failed = qfalse;
		script->compiled = fxLoadPass;
		fxPoolUsed[fxActivePool] += room;
	}
	script->busy = qfalse;
	fxParseBusy[state] = qfalse;

	return (script->failed) ? qfalse : qtrue;
}

// A script called by another one: it is compiled first, so that it is known
// to be there, and what it reads.
static int FX_NeedScript(fxParse_t* parse, const char* name)
{
	int index;

	index = FX_FindScript(name);
	if (index < 0)
	{
		FX_ParseError(parse, "there is no script named %s", name);
		return 0;
	}
	if (!FX_CompileScript(index))
	{
		FX_ParseError(parse, "the script %s does not compile", name);
		return 0;
	}
	return index + 1;
}

// ===== blocks =====

// <math> { block }, or { block }: the size word and everything after it
static qboolean FX_ParseSizedBlock(fxParse_t* parse, qboolean withMath)
{
	fxWord_t* sizePos = parse->out;

	if (!FX_OutInt(parse, 0))
	{
		return qfalse;
	}
	if (withMath && !FX_ParseMath(parse))
	{
		return qfalse;
	}
	if (!FX_ParseBlock(parse))
	{
		return qfalse;
	}
	*sizePos = (int)(parse->out - sizePos) * 4;
	return qtrue;
}

// What the body of an emitter reads before it writes it: that is what a
// particle gets of the script that gave birth to it. The mask is a list of
// runs in four byte words over the variables of the run: skip, copy, skip,
// copy, closed by a zero.
#define FX_MARK(member)   memset(marked + (FX_OFS(fxRun_t, member) - FX_STATE_OFS) / 4, 1, \
                                  sizeof(((fxRun_t*)0)->member) / 4)

static qboolean FX_MaskCreate(fxParse_t* parse, int* table, int* allocAdd)
{
	unsigned char   marked[FX_STATE_WORDS_MAX];
	unsigned int    mask = parse->readMask;
	int             maskIndex;
	int             modeCount;
	int             tableIndex;
	int             totalCount;
	int             checkVal;

	memset(marked, 0, sizeof(marked));

	if (mask & FX_MASK_SHADER)
	{
		FX_MARK(shader);
	}
	if (mask & FX_MASK_SIZE)
	{
		FX_MARK(size);
	}
	if (mask & FX_MASK_ROTATE)
	{
		FX_MARK(rotate);
	}
	if (mask & FX_MASK_COLOR)
	{
		FX_MARK(color);
	}
	if (mask & FX_MASK_PARENT)
	{
		FX_MARK(parent);
	}
	if (mask & FX_MASK_DIR)
	{
		FX_MARK(dir);
	}
	if (mask & FX_MASK_MODEL)
	{
		FX_MARK(model);
	}
	if (mask & FX_MASK_AXIS)
	{
		FX_MARK(axis);
	}
	if (mask & FX_MASK_ANGLES)
	{
		FX_MARK(angles);
	}
	if (mask & FX_MASK_WIDTH)
	{
		FX_MARK(width);
	}
	if (mask & FX_MASK_T0)
	{
		FX_MARK(t0);
	}
	if (mask & FX_MASK_T1)
	{
		FX_MARK(t1);
	}
	if (mask & FX_MASK_T2)
	{
		FX_MARK(t2);
	}
	if (mask & FX_MASK_T3)
	{
		FX_MARK(t3);
	}
	if (mask & FX_MASK_V0)
	{
		FX_MARK(v0);
	}
	if (mask & FX_MASK_V1)
	{
		FX_MARK(v1);
	}
	if (mask & FX_MASK_V2)
	{
		FX_MARK(v2);
	}
	if (mask & FX_MASK_V3)
	{
		FX_MARK(v3);
	}

	maskIndex = 0;
	modeCount = 0;
	tableIndex = 0;
	totalCount = 0;
	checkVal = 0;
	while (maskIndex < FX_STATE_WORDS)
	{
		if (checkVal == marked[maskIndex])
		{
			maskIndex++;
			modeCount++;
			totalCount += checkVal;
		}
		else
		{
			if (tableIndex >= FX_EMIT_MASK_WORDS)
			{
				return FX_ParseError(parse, "what the emitter reads is too scattered for its mask");
			}
			checkVal ^= 1;
			table[tableIndex++] = modeCount;
			modeCount = 0;
		}
	}
	if (tableIndex >= FX_EMIT_MASK_WORDS)
	{
		return FX_ParseError(parse, "what the emitter reads is too scattered for its mask");
	}
	table[tableIndex++] = modeCount;
	if (modeCount)
	{
		if (tableIndex >= FX_EMIT_MASK_WORDS)
		{
			return FX_ParseError(parse, "what the emitter reads is too scattered for its mask");
		}
		table[tableIndex++] = 0;
	}

	*allocAdd += totalCount * 4;
	return qtrue;
}

// emitter <life> { body }: the body is the particle, and how it moves and
// what it does at the end belong to the header in front of it
static qboolean FX_ParseEmitter(fxParse_t* parse)
{
	fxRunEmitter_t* emitter;
	fxRunEmitter_t* oldEmitter;
	unsigned int    oldReadMask;
	unsigned int    oldWriteMask;
	unsigned int    newReadMask;
	int             oldLoopDepth;

	if (!FX_OutCmd(parse, fxCmdEmitter))
	{
		return qfalse;
	}
	emitter = FX_OutZero(parse, (int)sizeof(fxRunEmitter_t));
	if (!emitter)
	{
		return qfalse;
	}

	oldEmitter = parse->emitter;
	oldReadMask = parse->readMask;
	oldWriteMask = parse->writeMask;
	oldLoopDepth = parse->loopDepth;

	// the life is read with what is around the emitter
	if (!FX_ParseMath(parse))
	{
		return qfalse;
	}
	// the body follows the life
	emitter->emitRun = (int)(parse->out - (fxWord_t*)emitter);

	// the body starts clean: what it reads is what a particle gets of it
	parse->emitter = emitter;
	parse->loopDepth = 0;
	parse->readMask = 0;
	parse->writeMask = 0;
	if (!FX_ParseBlock(parse))
	{
		return qfalse;
	}
	if (!FX_MaskCreate(parse, emitter->mask, &emitter->allocSize))
	{
		return qfalse;
	}

	emitter->allocSize += (int)sizeof(fxEntity_t);
	emitter->size = (int)((char*)parse->out - (char*)emitter);

	newReadMask = parse->readMask;
	parse->readMask = oldReadMask;
	parse->writeMask = oldWriteMask;
	parse->loopDepth = oldLoopDepth;
	FX_ParseRead(parse, newReadMask);
	parse->emitter = oldEmitter;
	return qtrue;
}

// { command command ... }: closed by a halt for the run that was called into it
static qboolean FX_ParseBlock(fxParse_t* parse)
{
	const char*         token = parse->token;
	fxRunEmitter_t*     emitter;

	if (++parse->blockDepth > FX_MAX_BLOCK_DEPTH)
	{
		return FX_ParseError(parse, "the blocks are nested too deep");
	}

	if (!FX_ParseToken(parse, qtrue))
	{
		return FX_ParseError(parse, "the { that opens a block is missing");
	}
	if (Q_stricmp(token, "{"))
	{
		return FX_ParseError(parse, "a block opens with {, not with %s", token);
	}

	while (1)
	{
		if (!FX_ParseToken(parse, qtrue))
		{
			return FX_ParseError(parse, "the } that closes a block is missing");
		}

		// In the body of an emitter: how it moves, and what it does when it
		// is over. These belong to the emitter, they are not commands.
		emitter = parse->emitter;
		if (emitter)
		{
			if (!Q_stricmp(token, "moveGravity"))
			{
				if (!FX_ParseFloatToken(parse, &emitter->gravity))
				{
					return qfalse;
				}
				emitter->flags |= FX_EMIT_MOVE;
				continue;
			}
			if (!Q_stricmp(token, "moveBounce"))
			{
				if (!FX_ParseFloatToken(parse, &emitter->gravity)
				        || !FX_ParseFloatToken(parse, &emitter->bounceFactor))
				{
					return qfalse;
				}
				emitter->flags |= FX_EMIT_MOVE | FX_EMIT_TRACE;
				continue;
			}
			if (!Q_stricmp(token, "impactDeath"))
			{
				if (!FX_ParseFloatToken(parse, &emitter->gravity))
				{
					return qfalse;
				}
				emitter->flags |= FX_EMIT_MOVE | FX_EMIT_TRACE | FX_EMIT_IMPACT;
				continue;
			}
			if (!Q_stricmp(token, "moveDrag"))
			{
				// <seconds> <fall> <gravity>: its velocity is a way, all of it in
				// the first so many seconds and ever more slowly, as the air takes
				// the speed of a drop of blood
				if (!FX_ParseFloatToken(parse, &emitter->dragStop)
				        || !FX_ParseFloatToken(parse, &emitter->dragFall)
				        || !FX_ParseFloatToken(parse, &emitter->gravity))
				{
					return qfalse;
				}
				if (emitter->dragStop < 0 || emitter->dragFall < 0)
				{
					return FX_ParseError(parse, "moveDrag takes a time and a distance, not %f and %f",
					                     emitter->dragStop, emitter->dragFall);
				}
				emitter->flags |= FX_EMIT_MOVE | FX_EMIT_DRAG;
				continue;
			}
			if (!Q_stricmp(token, "gib"))
			{
				// a piece of a body: <name of a number>, how hard a blast throws
				// it by its size
				unsigned int mask;

				if (!FX_ParseWord(parse, "name of a number")
				        || !FX_MatchFloat(parse->token, &emitter->gibRate, &mask))
				{
					return FX_ParseError(parse, "%s is not a number of the run", parse->token);
				}
				FX_ParseRead(parse, mask);
				emitter->flags |= FX_EMIT_GIB;
				continue;
			}
			if (!Q_stricmp(token, "turn"))
			{
				// <pitch> <yaw> <roll>: three numbers of the run, the rates it
				// turns at from the angles it is born with, in degrees a second
				int i;

				for (i = 0; i < 3; i++)
				{
					unsigned int mask;

					if (!FX_ParseWord(parse, "name of a number"))
					{
						return qfalse;
					}
					if (!FX_MatchFloat(parse->token, &emitter->turn[i], &mask))
					{
						return FX_ParseError(parse, "%s is not a number of the run", parse->token);
					}
					FX_ParseRead(parse, mask);
				}
				emitter->flags |= FX_EMIT_TURN;
				continue;
			}
			if (!Q_stricmp(token, "sink"))
			{
				if (!FX_ParseFloatToken(parse, &emitter->sinkDelay)
				        || !FX_ParseFloatToken(parse, &emitter->sinkDepth))
				{
					return qfalse;
				}
				if (emitter->sinkDelay < 0 || emitter->sinkDelay >= 1)
				{
					return FX_ParseError(parse, "%f is not a moment of the life between 0 and 1",
					                     emitter->sinkDelay);
				}
				// scaled up: from then on the life that is left counts as one
				emitter->sinkDepth *= 1.0f / (1.0f - emitter->sinkDelay);
				emitter->flags |= FX_EMIT_MOVE | FX_EMIT_SINK;
				continue;
			}
			if (!Q_stricmp(token, "impact") || !Q_stricmp(token, "death"))
			{
				// skipped where the emitter is run, run when it hits, or when it is over
				fxWord_t* cmd;
				fxWord_t* size;
				int impact = (!Q_stricmp(token, "impact")) ? qtrue : qfalse;

				if (impact)
				{
					if (!FX_ParseFloatToken(parse, &emitter->impactSpeed))
					{
						return qfalse;
					}
					// compared with the square of the speed
					emitter->impactSpeed *= emitter->impactSpeed;
					emitter->flags |= FX_EMIT_MOVE | FX_EMIT_TRACE;
				}

				cmd = parse->out;
				if (!FX_OutCmd(parse, fxCmdSkip))
				{
					return qfalse;
				}
				size = parse->out;
				if (!FX_OutInt(parse, 0))
				{
					return qfalse;
				}
				if (!FX_ParseBlock(parse))
				{
					return qfalse;
				}
				*size = (int)(parse->out - size) * 4;
				// the run starts after the command and the size: the skip is for the run that goes straight on
				if (impact)
				{
					emitter->impactRun = (int)(cmd - (fxWord_t*)emitter) + 2;
				}
				else
				{
					emitter->deathRun = (int)(cmd - (fxWord_t*)emitter) + 2;
				}
				continue;
			}
		}

		if (!Q_stricmp(token, "}"))
		{
			parse->blockDepth--;
			return FX_OutCmd(parse, fxCmdHalt);
		}
		else if (!Q_stricmp(token, "kill"))
		{
			if (!FX_OutCmd(parse, fxCmdKill))
			{
				return qfalse;
			}
		}
		else if (!Q_stricmp(token, "emitter") || !Q_stricmp(token, "entity"))
		{
			if (!FX_ParseEmitter(parse))
			{
				return qfalse;
			}
		}
		else if (!Q_stricmp(token, "repeat"))
		{
			if (!FX_OutCmd(parse, fxCmdRepeat))
			{
				return qfalse;
			}
			parse->loopDepth++;
			if (!FX_ParseSizedBlock(parse, qtrue))
			{
				return qfalse;
			}
			parse->loopDepth--;
		}
		else if (!Q_stricmp(token, "interval"))
		{
			if (!FX_OutCmd(parse, fxCmdInterval))
			{
				return qfalse;
			}
			parse->loopDepth++;
			if (!FX_ParseSizedBlock(parse, qtrue))
			{
				return qfalse;
			}
			parse->loopDepth--;
		}
		else if (!Q_stricmp(token, "once"))
		{
			if (!FX_OutCmd(parse, fxCmdOnce))
			{
				return qfalse;
			}
			if (!FX_ParseSizedBlock(parse, qfalse))
			{
				return qfalse;
			}
		}
		else if (!Q_stricmp(token, "distance"))
		{
			if (!FX_OutCmd(parse, fxCmdDistance))
			{
				return qfalse;
			}
			parse->loopDepth++;
			if (!FX_ParseSizedBlock(parse, qtrue))
			{
				return qfalse;
			}
			parse->loopDepth--;
			FX_ParseRead(parse, FX_MASK_ORIGIN);
		}
		else if (!Q_stricmp(token, "if"))
		{
			// if <math> { .. } elif <math> { .. } else { .. }: every test with
			// the size of its block in front of it, the block of the else last
			fxRunIf_t* runIf;
			fxWord_t* size;
			int testCount = 1;

			if (!FX_OutCmd(parse, fxCmdIf))
			{
				return qfalse;
			}
			runIf = FX_OutZero(parse, (int)sizeof(fxRunIf_t));
			if (!runIf)
			{
				return qfalse;
			}

			if (!FX_ParseMath(parse))
			{
				return qfalse;
			}
			size = parse->out;
			if (!FX_OutInt(parse, 0) || !FX_ParseBlock(parse))
			{
				return qfalse;
			}
			*size = (int)(parse->out - size - 1) * 4;

			while (FX_ParseToken(parse, qfalse))
			{
				if (!Q_stricmp(token, "elif"))
				{
					testCount++;
					if (!FX_ParseMath(parse))
					{
						return qfalse;
					}
					size = parse->out;
					if (!FX_OutInt(parse, 0) || !FX_ParseBlock(parse))
					{
						return qfalse;
					}
					*size = (int)(parse->out - size - 1) * 4;
				}
				else if (!Q_stricmp(token, "else"))
				{
					runIf->elseStep = 1;
					if (!FX_ParseBlock(parse))
					{
						return qfalse;
					}
					break;
				}
				else
				{
					return FX_ParseError(parse, "%s is not expected after an if", token);
				}
			}

			runIf->testCount = testCount;
			runIf->size = (int)((char*)parse->out - (char*)runIf);
		}
		else if (!Q_stricmp(token, "Sprite"))
		{
			if (!FX_OutCmd(parse, fxCmdSprite) || !FX_ParseRenderFx(parse, "sprite", qfalse))
			{
				return qfalse;
			}
			FX_ParseRead(parse, FX_MASK_ORIGIN | FX_MASK_COLOR | FX_MASK_ROTATE | FX_MASK_SHADER | FX_MASK_SIZE);
		}
		else if (!Q_stricmp(token, "Spark"))
		{
			if (!FX_OutCmd(parse, fxCmdSpark) || !FX_ParseRenderFx(parse, "spark", qtrue))
			{
				return qfalse;
			}
			FX_ParseRead(parse, FX_MASK_ORIGIN | FX_MASK_VELOCITY | FX_MASK_COLOR | FX_MASK_SHADER | FX_MASK_SIZE | FX_MASK_WIDTH);
		}
		else if (!Q_stricmp(token, "Quad"))
		{
			if (!FX_OutCmd(parse, fxCmdQuad) || !FX_ParseRenderFx(parse, "quad", qtrue))
			{
				return qfalse;
			}
			FX_ParseRead(parse, FX_MASK_ORIGIN | FX_MASK_COLOR | FX_MASK_ROTATE | FX_MASK_SHADER | FX_MASK_SIZE | FX_MASK_DIR);
		}
		else if (!Q_stricmp(token, "Beam"))
		{
			if (!FX_OutCmd(parse, fxCmdBeam) || !FX_ParseRenderFx(parse, "beam", qtrue))
			{
				return qfalse;
			}
			FX_ParseRead(parse, FX_MASK_ORIGIN | FX_MASK_COLOR | FX_MASK_ROTATE | FX_MASK_SHADER | FX_MASK_SIZE | FX_MASK_DIR);
		}
		else if (!Q_stricmp(token, "Rings"))
		{
			if (!FX_OutCmd(parse, fxCmdRings) || !FX_ParseRenderFx(parse, "rings", qtrue))
			{
				return qfalse;
			}
			FX_ParseRead(parse, FX_MASK_ORIGIN | FX_MASK_COLOR | FX_MASK_ROTATE | FX_MASK_SHADER | FX_MASK_SIZE | FX_MASK_WIDTH | FX_MASK_DIR);
		}
		else if (!Q_stricmp(token, "anglesModel"))
		{
			if (!FX_OutCmd(parse, fxCmdAnglesModel) || !FX_ParseRenderFx(parse, "anglesModel", qfalse))
			{
				return qfalse;
			}
			FX_ParseRead(parse, FX_MASK_ORIGIN | FX_MASK_COLOR | FX_MASK_SHADER | FX_MASK_SIZE | FX_MASK_ANGLES | FX_MASK_MODEL);
		}
		else if (!Q_stricmp(token, "axisModel"))
		{
			if (!FX_OutCmd(parse, fxCmdAxisModel) || !FX_ParseRenderFx(parse, "axisModel", qfalse))
			{
				return qfalse;
			}
			FX_ParseRead(parse, FX_MASK_ORIGIN | FX_MASK_COLOR | FX_MASK_SHADER | FX_MASK_SIZE | FX_MASK_AXIS | FX_MASK_MODEL);
		}
		else if (!Q_stricmp(token, "dirModel"))
		{
			if (!FX_OutCmd(parse, fxCmdDirModel) || !FX_ParseRenderFx(parse, "dirModel", qfalse))
			{
				return qfalse;
			}
			FX_ParseRead(parse, FX_MASK_ORIGIN | FX_MASK_COLOR | FX_MASK_SHADER | FX_MASK_SIZE | FX_MASK_DIR | FX_MASK_MODEL | FX_MASK_ROTATE);
		}
		else if (!Q_stricmp(token, "Light"))
		{
			if (!FX_OutCmd(parse, fxCmdLight))
			{
				return qfalse;
			}
			FX_ParseRead(parse, FX_MASK_ORIGIN | FX_MASK_COLOR | FX_MASK_SIZE);
		}
		else if (!Q_stricmp(token, "Decal"))
		{
			// energy is the mark of an energy weapon, alpha the one of blood,
			// temp lasts one frame. A number is how long it lasts, in seconds.
			fxRunDecal_t decal;

			decal.flags = 0;
			decal.life = 10000;
			if (!FX_OutCmd(parse, fxCmdDecal))
			{
				return qfalse;
			}
			while (FX_ParseToken(parse, qfalse))
			{
				if (!Q_stricmp(token, "}"))
				{
					if (!FX_ParseReverse(parse))
					{
						return qfalse;
					}
					break;
				}
				if (!Q_stricmp(token, "temp"))
				{
					decal.flags |= DECAL_TEMP;
				}
				else if (!Q_stricmp(token, "alpha"))
				{
					decal.flags |= DECAL_ALPHA;
				}
				else if (!Q_stricmp(token, "energy"))
				{
					decal.flags |= DECAL_ENERGY;
				}
				else if (!FX_ValidNumber(parse))
				{
					return qfalse;
				}
				else
				{
					decal.life = (int)(atof(token) * 1000);
				}
			}
			if (decal.life <= 0)
			{
				decal.life = 10000;
			}
			if (!FX_OutBytes(parse, &decal, sizeof(decal)))
			{
				return qfalse;
			}
			FX_ParseRead(parse, FX_MASK_ORIGIN | FX_MASK_COLOR | FX_MASK_SIZE | FX_MASK_DIR);
		}
		else if (!Q_stricmp(token, "Trace"))
		{
			if (!FX_OutCmd(parse, fxCmdTrace))
			{
				return qfalse;
			}
			FX_ParseRead(parse, FX_MASK_ORIGIN | FX_MASK_DIR);
			FX_ParseWrite(parse, FX_MASK_ORIGIN | FX_MASK_DIR);
		}
		else if (!Q_stricmp(token, "vibrate"))
		{
			fxRunVibrate_t vibrate;

			if (!FX_ParseFloatToken(parse, &vibrate.strength)
			        || !FX_OutCmd(parse, fxCmdVibrate)
			        || !FX_OutBytes(parse, &vibrate, sizeof(vibrate)))
			{
				return qfalse;
			}
			FX_ParseRead(parse, FX_MASK_ORIGIN);
		}
		else if (!Q_stricmp(token, "shaderClear"))
		{
			fxRunShader_t shader;

			shader.shader = 0;
			if (!FX_OutCmd(parse, fxCmdShader) || !FX_OutBytes(parse, &shader, sizeof(shader)))
			{
				return qfalse;
			}
			FX_ParseWrite(parse, FX_MASK_SHADER);
		}
		else if (!Q_stricmp(token, "shader"))
		{
			fxRunShader_t shader;

			if (!FX_ParseWord(parse, "name of a shader")
			        || !FX_MatchShader(parse, &shader.shader)
			        || !FX_OutCmd(parse, fxCmdShader)
			        || !FX_OutBytes(parse, &shader, sizeof(shader)))
			{
				return qfalse;
			}
			FX_ParseWrite(parse, FX_MASK_SHADER);
		}
		else if (!Q_stricmp(token, "model"))
		{
			fxRunModel_t model;

			if (!FX_ParseWord(parse, "name of a model")
			        || !FX_MatchModel(parse, &model.model)
			        || !FX_OutCmd(parse, fxCmdModel)
			        || !FX_OutBytes(parse, &model, sizeof(model)))
			{
				return qfalse;
			}
			FX_ParseWrite(parse, FX_MASK_MODEL);
		}
		else if (!Q_stricmp(token, "sound"))
		{
			fxRunSound_t sound;

			if (!FX_ParseWord(parse, "name of a sound")
			        || !FX_MatchSound(parse, &sound.handle)
			        || !FX_OutCmd(parse, fxCmdSound)
			        || !FX_OutBytes(parse, &sound, sizeof(sound)))
			{
				return qfalse;
			}
			FX_ParseRead(parse, FX_MASK_ORIGIN);
		}
		else if (!Q_stricmp(token, "loopSound"))
		{
			// the sound of an entity: it lasts while the entity gives it every frame
			fxRunLoopSound_t loopSound;

			if (!FX_ParseWord(parse, "name of a sound"))
			{
				return qfalse;
			}
			loopSound.handle = trap_S_RegisterSound(token, qfalse);
			if (!FX_OutCmd(parse, fxCmdLoopSound)
			        || !FX_OutBytes(parse, &loopSound, sizeof(loopSound)))
			{
				return qfalse;
			}
			FX_ParseRead(parse, FX_MASK_ORIGIN | FX_MASK_VELOCITY);
		}
		else if (!Q_stricmp(token, "shaderList"))
		{
			if (!FX_ParseListCommand(parse, fxCmdShaderList, "shader", FX_MatchShader, qtrue))
			{
				return qfalse;
			}
			FX_ParseWrite(parse, FX_MASK_SHADER);
		}
		else if (!Q_stricmp(token, "modelList"))
		{
			if (!FX_ParseListCommand(parse, fxCmdModelList, "model", FX_MatchModel, qtrue))
			{
				return qfalse;
			}
			FX_ParseWrite(parse, FX_MASK_MODEL);
		}
		else if (!Q_stricmp(token, "colorList"))
		{
			if (!FX_ParseListCommand(parse, fxCmdColorList, "color", FX_MatchColor, qtrue))
			{
				return qfalse;
			}
			FX_ParseWrite(parse, FX_MASK_COLOR);
		}
		else if (!Q_stricmp(token, "colorBlend"))
		{
			if (!FX_ParseListCommand(parse, fxCmdColorBlend, "color", FX_MatchColor, qtrue))
			{
				return qfalse;
			}
			FX_ParseWrite(parse, FX_MASK_COLOR);
		}
		else if (!Q_stricmp(token, "soundList"))
		{
			if (!FX_ParseListCommand(parse, fxCmdSoundList, "sound", FX_MatchSound, qfalse))
			{
				return qfalse;
			}
			FX_ParseRead(parse, FX_MASK_ORIGIN);
		}
		else if (!Q_stricmp(token, "alphaFade") || !Q_stricmp(token, "colorFade"))
		{
			// from a moment of the life on it fades out, to nothing at the end
			// token is the parser's buffer: read which one it is before more is read
			fxRunAlphaFade_t fade;
			int cmd = (!Q_stricmp(token, "alphaFade")) ? fxCmdAlphaFade : fxCmdColorFade;

			if (!FX_ParseFloatToken(parse, &fade.delay))
			{
				return qfalse;
			}
			if (fade.delay < 0 || fade.delay >= 1)
			{
				return FX_ParseError(parse, "%f is not a moment of the life between 0 and 1", fade.delay);
			}
			fade.scale = -255.0f / (1.0f - fade.delay);
			if (!FX_OutCmd(parse, cmd) || !FX_OutBytes(parse, &fade, sizeof(fade)))
			{
				return qfalse;
			}
			FX_ParseRead(parse, FX_MASK_COLOR);
			FX_ParseWrite(parse, FX_MASK_COLOR);
		}
		else if (!Q_stricmp(token, "color"))
		{
			fxRunColor_t color;

			if (!FX_ParseToken(parse, qfalse))
			{
				return FX_ParseError(parse, "the color is missing: red, green and blue");
			}
			if (!FX_MatchColor(parse, color.value)
			        || !FX_OutCmd(parse, fxCmdColor)
			        || !FX_OutBytes(parse, &color, sizeof(color)))
			{
				return qfalse;
			}
			FX_ParseWrite(parse, FX_MASK_COLOR);
		}
		else if (!Q_stricmp(token, "colorScale"))
		{
			if (!FX_OutCmd(parse, fxCmdColorScale) || !FX_ParseMath(parse))
			{
				return qfalse;
			}
			FX_ParseRead(parse, FX_MASK_COLOR);
			FX_ParseWrite(parse, FX_MASK_COLOR);
		}
		else if (!Q_stricmp(token, "colorHue"))
		{
			if (!FX_OutCmd(parse, fxCmdColorHue) || !FX_ParseMath(parse))
			{
				return qfalse;
			}
			FX_ParseWrite(parse, FX_MASK_COLOR);
		}
		else if (!Q_stricmp(token, "red") || !Q_stricmp(token, "green")
		        || !Q_stricmp(token, "blue") || !Q_stricmp(token, "alpha"))
		{
			// one part of the color, from 0 to 1
			fxRunColorMath_t colorMath;

			if (!Q_stricmp(token, "red"))
			{
				colorMath.index = 0;
			}
			else if (!Q_stricmp(token, "green"))
			{
				colorMath.index = 1;
			}
			else if (!Q_stricmp(token, "blue"))
			{
				colorMath.index = 2;
			}
			else
			{
				colorMath.index = 3;
			}
			if (!FX_OutCmd(parse, fxCmdColorMath)
			        || !FX_OutBytes(parse, &colorMath, sizeof(colorMath))
			        || !FX_ParseMath(parse))
			{
				return qfalse;
			}
			FX_ParseWrite(parse, FX_MASK_COLOR);
		}
		else if (!Q_stricmp(token, "wobble"))
		{
			fxRunWobble_t wobble;

			if (!FX_ParseVectorRead(parse, &wobble.src) || !FX_ParseVectorWrite(parse, &wobble.dst)
			        || !FX_OutCmd(parse, fxCmdWobble)
			        || !FX_OutBytes(parse, &wobble, sizeof(wobble))
			        || !FX_ParseMath(parse))
			{
				return qfalse;
			}
		}
		else if (!Q_stricmp(token, "makeAngles") || !Q_stricmp(token, "inverse")
		        || !Q_stricmp(token, "normalize") || !Q_stricmp(token, "perpendicular"))
		{
			// a vector read, and the one to write to when it is not that one
			// token is the parser's buffer: read which one it is before more is read
			fxRunMakeAngles_t move;
			int cmd;

			if (!Q_stricmp(token, "makeAngles"))
			{
				cmd = fxCmdMakeAngles;
			}
			else if (!Q_stricmp(token, "inverse"))
			{
				cmd = fxCmdInverse;
			}
			else if (!Q_stricmp(token, "normalize"))
			{
				cmd = fxCmdNormalize;
			}
			else
			{
				cmd = fxCmdPerpendicular;
			}

			if (!FX_ParseVectorRead(parse, &move.src))
			{
				return qfalse;
			}
			move.dst = move.src;
			if (!FX_ParseVectorOptional(parse, &move.dst))
			{
				return qfalse;
			}

			if (!FX_OutCmd(parse, cmd) || !FX_OutBytes(parse, &move, sizeof(move)))
			{
				return qfalse;
			}
		}
		else if (!Q_stricmp(token, "clear"))
		{
			fxRunClear_t clear;

			if (!FX_ParseVectorWrite(parse, &clear.dst)
			        || !FX_OutCmd(parse, fxCmdClear)
			        || !FX_OutBytes(parse, &clear, sizeof(clear)))
			{
				return qfalse;
			}
		}
		else if (!Q_stricmp(token, "random"))
		{
			fxRunRandom_t random;

			if (!FX_ParseVectorWrite(parse, &random.dst)
			        || !FX_OutCmd(parse, fxCmdRandom)
			        || !FX_OutBytes(parse, &random, sizeof(random)))
			{
				return qfalse;
			}
		}
		else if (!Q_stricmp(token, "vectorList"))
		{
			// vectorList <vector> <math> { x y z ... }: the vector of the list the
			// math picks, as colorList picks a color. Three numbers for each
			fxRunVectorList_t vectorList;
			fxWord_t* countPos;
			float sign;
			int numbers;

			if (!FX_ParseVectorWrite(parse, &vectorList.dst) || !FX_OutCmd(parse, fxCmdVectorList))
			{
				return qfalse;
			}
			countPos = parse->out;
			vectorList.count = 0;
			if (!FX_OutBytes(parse, &vectorList, sizeof(vectorList))
			        || !FX_ParseMath(parse) || !FX_ParseCompare(parse, "{"))
			{
				return qfalse;
			}
			numbers = 0;
			while (1)
			{
				if (!FX_ParseToken(parse, qtrue))
				{
					return FX_ParseError(parse, "a number of the vector list is missing, or its }");
				}
				if (!Q_stricmp(parse->token, "}"))
				{
					break;
				}
				if (numbers >= FX_MAX_LIST)
				{
					return FX_ParseError(parse, "the vector list has more than %d vectors", FX_MAX_LIST / 3);
				}
				// with its sign: where a piece sits in a body is measured from
				// the middle, and goes both ways
				sign = 1.0f;
				if (parse->token[0] == '-')
				{
					sign = -1.0f;
					memmove(parse->token, parse->token + 1, strlen(parse->token));
				}
				if (!FX_ValidNumber(parse) || !FX_OutFloat(parse, sign * (float)atof(parse->token)))
				{
					return qfalse;
				}
				numbers++;
			}
			if (!numbers || numbers % 3)
			{
				return FX_ParseError(parse, "a vector list takes three numbers for every vector, this one has %d",
				                     numbers);
			}
			*countPos = numbers / 3;
		}
		else if (!Q_stricmp(token, "solid"))
		{
			// solid <number> <vector>: 1 in the number where the point of the
			// vector is inside something solid, 0 where it is not
			fxRunSolid_t solid;
			unsigned int mask;

			if (!FX_ParseWord(parse, "name of a number"))
			{
				return qfalse;
			}
			if (!FX_MatchFloat(parse->token, &solid.dst, &mask))
			{
				return FX_ParseError(parse, "%s is not a number of the run", parse->token);
			}
			FX_ParseWrite(parse, mask);
			if (!FX_ParseVectorRead(parse, &solid.src)
			        || !FX_OutCmd(parse, fxCmdSolid)
			        || !FX_OutBytes(parse, &solid, sizeof(solid)))
			{
				return qfalse;
			}
		}
		else if (!Q_stricmp(token, "copy"))
		{
			fxRunCopy_t copy;

			if (!FX_ParseVectorRead(parse, &copy.src) || !FX_ParseVectorWrite(parse, &copy.dst)
			        || !FX_OutCmd(parse, fxCmdCopy)
			        || !FX_OutBytes(parse, &copy, sizeof(copy)))
			{
				return qfalse;
			}
		}
		else if (!Q_stricmp(token, "scale"))
		{
			fxRunScale_t scale;

			if (!FX_ParseVectorRead(parse, &scale.src) || !FX_ParseVectorWrite(parse, &scale.dst)
			        || !FX_OutCmd(parse, fxCmdScale)
			        || !FX_OutBytes(parse, &scale, sizeof(scale))
			        || !FX_ParseMath(parse))
			{
				return qfalse;
			}
		}
		else if (!Q_stricmp(token, "add") || !Q_stricmp(token, "sub"))
		{
			// token is the parser's buffer: read which one it is before more is read
			fxRunAdd_t add;
			int cmd = (!Q_stricmp(token, "add")) ? fxCmdAdd : fxCmdSub;

			if (!FX_ParseVectorRead(parse, &add.src1) || !FX_ParseVectorRead(parse, &add.src2)
			        || !FX_ParseVectorWrite(parse, &add.dst))
			{
				return qfalse;
			}
			if (!FX_OutCmd(parse, cmd) || !FX_OutBytes(parse, &add, sizeof(add)))
			{
				return qfalse;
			}
		}
		else if (!Q_stricmp(token, "addScale") || !Q_stricmp(token, "subScale"))
		{
			fxRunAddScale_t addScale;
			int cmd = (!Q_stricmp(token, "addScale")) ? fxCmdAddScale : fxCmdSubScale;

			if (!FX_ParseVectorRead(parse, &addScale.src) || !FX_ParseVectorRead(parse, &addScale.scale)
			        || !FX_ParseVectorWrite(parse, &addScale.dst))
			{
				return qfalse;
			}
			if (!FX_OutCmd(parse, cmd)
			        || !FX_OutBytes(parse, &addScale, sizeof(addScale))
			        || !FX_ParseMath(parse))
			{
				return qfalse;
			}
		}
		else if (!Q_stricmp(token, "rotateAround"))
		{
			fxRunRotateAround_t rotateAround;

			if (!FX_ParseVectorRead(parse, &rotateAround.src)
			        || !FX_ParseVectorRead(parse, &rotateAround.dir)
			        || !FX_ParseVectorWrite(parse, &rotateAround.dst)
			        || !FX_OutCmd(parse, fxCmdRotateAround)
			        || !FX_OutBytes(parse, &rotateAround, sizeof(rotateAround))
			        || !FX_ParseMath(parse))
			{
				return qfalse;
			}
		}
		else if (!Q_stricmp(token, "push") || !Q_stricmp(token, "pop"))
		{
			// the stack of the run: push reads, pop writes
			// token is the parser's buffer: read which one it is before more is read
			fxRunPush_t stack;
			unsigned int mask;
			qboolean push = (!Q_stricmp(token, "push")) ? qtrue : qfalse;

			if (!FX_ParseStackName(parse, &stack.offset, &stack.count, &mask))
			{
				return qfalse;
			}
			if (!FX_OutCmd(parse, push ? fxCmdPush : fxCmdPop)
			        || !FX_OutBytes(parse, &stack, sizeof(stack)))
			{
				return qfalse;
			}
			if (push)
			{
				FX_ParseRead(parse, mask);
			}
			else
			{
				FX_ParseWrite(parse, mask);
			}
		}
		else if (!Q_stricmp(token, "pushParent"))
		{
			fxRunPush_t push;

			if (!FX_ParseParentName(parse, &push.offset, &push.count)
			        || !FX_OutCmd(parse, fxCmdPushParent)
			        || !FX_OutBytes(parse, &push, sizeof(push)))
			{
				return qfalse;
			}
			FX_ParseRead(parse, FX_MASK_PARENT);
		}
		else if (!Q_stricmp(token, "script"))
		{
			// another script, run as if it stood here
			fxRunScript_t script;

			if (!FX_ParseWord(parse, "name of a script"))
			{
				return qfalse;
			}
			script.handle = FX_NeedScript(parse, token);
			if (!script.handle)
			{
				return qfalse;
			}
			// what it reads, the caller has to be given too
			FX_ParseRead(parse, fxScripts[script.handle - 1].readMask);
			if (!FX_OutCmd(parse, fxCmdScript) || !FX_OutBytes(parse, &script, sizeof(script)))
			{
				return qfalse;
			}
		}
		else
		{
			// a number of the run that is set: size 5 + rand
			fxRunValue_t value;
			unsigned int mask;

			if (!Q_stricmp(token, "delay"))
			{
				// delay <seconds>: the particle of the next emitter is born that
				// late. Not one an emitter hands on: the next one brings its own
				value.dst = FX_OFS(fxRun_t, delay);
				mask = 0;
			}
			else if (!FX_MatchFloat(token, &value.dst, &mask))
			{
				return FX_ParseError(parse, "%s is not a command", token);
			}
			if (!FX_OutCmd(parse, fxCmdValue)
			        || !FX_OutBytes(parse, &value, sizeof(value))
			        || !FX_ParseMath(parse))
			{
				return qfalse;
			}
			FX_ParseWrite(parse, mask);
		}
	}
	return qfalse;
}

// ===== the files =====

// A definition of a file: a new script, or a new source for one that is
// known. Its number, and so its handle, never changes.
static void FX_AddScript(const char* name, const char* text, int length)
{
	int index;
	int room;

	index = FX_FindScript(name);
	if (index < 0)
	{
		for (index = 0; index < fxScriptCount && fxScripts[index].used; index++)
		{
		}
		if (index >= FX_MAX_SCRIPTS)
		{
			CG_Printf(S_COLOR_YELLOW "fx: more than %d scripts, %s is left out\n", FX_MAX_SCRIPTS, name);
			return;
		}
		if (index == fxScriptCount)
		{
			fxScriptCount++;
		}
		memset(&fxScripts[index], 0, sizeof(fxScripts[index]));
		Q_strncpyz(fxScripts[index].name, name, FX_MAX_NAME);
		fxScripts[index].used = qtrue;
		fxScripts[index].codeOfs = -1;
	}

	room = FX_TEXT_BYTES - fxTextUsed;
	if (length >= room)
	{
		CG_Printf(S_COLOR_YELLOW "fx: the scripts take more than %d bytes of text, %s is left out\n",
		          FX_TEXT_BYTES, name);
		return;
	}
	memcpy(fxText + fxTextUsed, text, length);
	fxText[fxTextUsed + length] = 0;
	fxScripts[index].text = fxText + fxTextUsed;
	fxScripts[index].pass = fxLoadPass;
	fxTextUsed += length + 1;
}

// the comments out, and the returns of a Mac: the parser wants its lines plain
static void FX_StripComments(char* text)
{
	char* out = text;
	char* in = text;

	while (*in)
	{
		if (in[0] == '/' && in[1] == '/')
		{
			while (*in && *in != '\n')
			{
				in++;
			}
		}
		else if (in[0] == '/' && in[1] == '*')
		{
			// the lines inside stay, the messages count them
			in += 2;
			while (*in && !(in[0] == '*' && in[1] == '/'))
			{
				if (*in == '\n')
				{
					*out++ = '\n';
				}
				in++;
			}
			if (*in)
			{
				in += 2;
			}
			*out++ = ' ';
		}
		else if (*in == '\r')
		{
			in++;
		}
		else
		{
			*out++ = *in++;
		}
	}
	*out = 0;
}

// "name { body }" again and again
static void FX_ScanScripts(char* text, const char* fileName)
{
	char* p = text;

	while (1)
	{
		char* name;
		char* section;
		int depth = 0;

		while (*p == ' ' || *p == '\t' || *p == '\n')
		{
			p++;
		}
		if (!*p)
		{
			break;
		}

		name = p;
		while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '{')
		{
			p++;
		}
		if (*p == '{')
		{
			// the name is not closed yet: close it for the message
			char brace = *p;

			*p = 0;
			CG_Printf(S_COLOR_YELLOW "fx: %s: a blank is missing between the name %s and its {\n",
			          fileName, name);
			*p = brace;
			return;
		}
		if (*p)
		{
			*p++ = 0;
		}
		while (*p == ' ' || *p == '\t' || *p == '\n')
		{
			p++;
		}
		if (*p != '{')
		{
			CG_Printf(S_COLOR_YELLOW "fx: %s: the { of %s is missing\n", fileName, name);
			return;
		}

		section = p;
		while (*p)
		{
			if (*p == '{')
			{
				depth++;
			}
			else if (*p == '}')
			{
				depth--;
				if (!depth)
				{
					p++;
					break;
				}
			}
			p++;
		}
		if (depth)
		{
			CG_Printf(S_COLOR_YELLOW "fx: %s: the } of %s is missing\n", fileName, name);
			return;
		}

		// from the brace to the brace: the next script may follow at once
		FX_AddScript(name, section, (int)(p - section));
	}
}

static void FX_ReadScriptFile(const char* fileName)
{
	fileHandle_t    handle = 0;
	int length;

	length = trap_FS_FOpenFile(fileName, &handle, FS_READ);
	if (length < 0 || !handle)
	{
		// there is no such file
		return;
	}

	if (length >= FX_FILE_BYTES)
	{
		CG_Printf(S_COLOR_YELLOW "fx: %s is too big, %d bytes at most\n", fileName, FX_FILE_BYTES - 1);
	}
	else
	{
		if (length > 0)
		{
			trap_FS_Read(fxFileBuffer, length, handle);
		}
		fxFileBuffer[length] = 0;
		FX_StripComments(fxFileBuffer);
		FX_ScanScripts(fxFileBuffer, fileName);
	}

	trap_FS_FCloseFile(handle);
}

// Reads the files again and compiles everything into the other pool. A script
// that does not compile this time keeps the code it had, until the reload
// after this one, when its pool is the one that is written over.
void FX_LoadScripts(void)
{
	int newPool = 1 - fxActivePool;
	int i;
	int compiled = 0;
	int failed = 0;

	fxLoadPass++;

	// what points into the pool that is compiled into now is gone: all is made again
	for (i = 0; i < fxScriptCount; i++)
	{
		if (fxScripts[i].pool == newPool)
		{
			fxScripts[i].codeOfs = -1;
			fxScripts[i].codeLen = 0;
		}
		fxScripts[i].failed = qfalse;
	}
	fxPoolUsed[newPool] = 0;
	fxActivePool = newPool;
	fxTextUsed = 0;

	for (i = 0; i < FX_FILE_COUNT; i++)
	{
		FX_ReadScriptFile(fxFiles[i]);
	}

	// a script that is in no file any more
	for (i = 0; i < fxScriptCount; i++)
	{
		if (fxScripts[i].used && fxScripts[i].pass != fxLoadPass)
		{
			fxScripts[i].used = qfalse;
			fxScripts[i].codeOfs = -1;
			fxScripts[i].codeLen = 0;
		}
	}

	for (i = 0; i < fxScriptCount; i++)
	{
		if (!fxScripts[i].used)
		{
			continue;
		}
		if (FX_CompileScript(i))
		{
			compiled++;
		}
		else
		{
			failed++;
		}
	}

	// the names the cgame asks for by their own
	FX_RegisterScripts();

	CG_Printf("fx: %d scripts compiled", compiled);
	if (failed)
	{
		CG_Printf(S_COLOR_YELLOW ", %d do not compile\n", failed);
	}
	else
	{
		CG_Printf("\n");
	}
}

// ===== what the cgame calls =====

void FX_Init(void)
{
	memset(&fx, 0, sizeof(fx));
	memset(fxScripts, 0, sizeof(fxScripts));
	memset(fxParseBusy, 0, sizeof(fxParseBusy));
	fxScriptCount = 0;
	fxPoolUsed[0] = 0;
	fxPoolUsed[1] = 0;
	fxActivePool = 0;
	fxTextUsed = 0;
	fxLoadPass = 0;

	FX_CvarReset();
	FX_Reset();
	FX_LoadScripts();
}

fxHandle_t FX_Register(const char* name)
{
	int index;

	index = FX_FindScript(name);
	if (index < 0 || !FX_CompileScript(index))
	{
		return 0;
	}
	return index + 1;
}

const fxWord_t* FX_ScriptCode(fxHandle_t handle)
{
	if (handle <= 0 || handle > fxScriptCount)
	{
		return NULL;
	}
	if (fxScripts[handle - 1].codeOfs < 0)
	{
		return NULL;
	}
	return &fxScriptPool[fxScripts[handle - 1].pool][fxScripts[handle - 1].codeOfs];
}

const char* FX_ScriptName(fxHandle_t handle)
{
	if (handle <= 0 || handle > fxScriptCount)
	{
		return "";
	}
	return fxScripts[handle - 1].name;
}

// fxList: what is there, and what it takes
void FX_List(void)
{
	int i;
	int compiled = 0;
	int failed = 0;
	int bytes = 0;

	CG_Printf("-------------------- FX scripts --------------------\n");
	CG_Printf("cg_fx is %s\n", cg_fx.integer ? "on" : "off");

	for (i = 0; i < fxScriptCount; i++)
	{
		const fxScript_t* script = &fxScripts[i];

		if (!script->used)
		{
			continue;
		}
		if (script->codeOfs >= 0)
		{
			compiled++;
			bytes += script->codeLen;
			CG_Printf("%s  %d bytes\n", script->name, script->codeLen);
		}
		else
		{
			failed++;
			CG_Printf(S_COLOR_YELLOW "%s  does not compile\n", script->name);
		}
	}

	CG_Printf("%d scripts, %d bytes of code in a pool of %d; %d do not compile\n",
	          compiled, bytes, FX_SCRIPT_POOL_WORDS * 4, failed);
	CG_Printf("this frame: %d particles (%d bytes), %d states (%d bytes)\n",
	          fx.last.entityCount, -fx.last.entitySize, fx.last.activeCount, -fx.last.activeSize);
}

// fxStats: what became of the particles that trace (sparks, the pieces of a
// body), since the last fxStats. What is alive is in none of it yet.
void FX_Stats(void)
{
	CG_Printf("-------------------- FX particles that trace --------------------\n");
	CG_Printf("since the last fxStats:\n");
	CG_Printf("  %d born\n", fx.stats.born);
	CG_Printf("  %d came to rest\n", fx.stats.rest);
	CG_Printf("  %d ended where their trace began in something solid\n", fx.stats.buried);
	CG_Printf("  %d had their life over before they came to rest (burnt out in the air, or through a floor on first touching it)\n",
	          fx.stats.inflight);
	CG_Printf("  %d were under a floor they had bounced on (through it, or over an edge)\n", fx.stats.through);
	CG_Printf("every particle born since then, drops and puffs included: %d\n", fx.stats.bornAny);
	CG_Printf("alive now: %d of %d\n", fx.entityLive, FX_MAX_ENTITIES);
	memset(&fx.stats, 0, sizeof(fx.stats));
}

// fxReload: the files are read again, to try a change without leaving the game
void FX_Reload(void)
{
	FX_LoadScripts();
	FX_Reset();
}

// fxFire <script>: to try a script out. It runs in the next frame in front of
// the eye: on the wall that is looked at, with the normal of the wall as its
// direction, or in the air, looking away from the eye.
void FX_Fire(const char* name)
{
	fxHandle_t  handle;
	fxParent_t  parent;
	trace_t     trace;
	vec3_t      end;

	handle = FX_Register(name);
	if (!FX_Active(handle))
	{
		CG_Printf(S_COLOR_YELLOW "fx: there is no script ^7%s^7 that runs, or cg_fx is off\n", name);
		return;
	}

	memset(&parent, 0, sizeof(parent));
	VectorMA(cg.refdef.vieworg, 1000, cg.refdef.viewaxis[0], end);
	CG_Trace(&trace, cg.refdef.vieworg, NULL, NULL, end, cg.predictedPlayerState.clientNum, MASK_SOLID);

	VectorCopy(trace.endpos, parent.origin);
	if (trace.fraction < 1.0f)
	{
		VectorCopy(trace.plane.normal, parent.dir);
	}
	else
	{
		VectorCopy(cg.refdef.viewaxis[0], parent.dir);
	}
	VectorCopy(cg.refdefViewAngles, parent.angles);
	AnglesToAxis(parent.angles, parent.axis);
	memset(parent.color, 255, sizeof(parent.color));
	parent.flags = FXP_ORIGIN | FXP_DIR | FXP_ANGLES | FXP_AXIS | FXP_COLOR | FXP_SIZE;
	parent.size = 1.0f;

	fx.fire = handle;
	fx.fireParent = parent;
}

