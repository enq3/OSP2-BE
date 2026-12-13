#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <cstdarg>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include <cgame/cg_local.h>
#include <cgame/fx.h>
#include <cgame/fx_local.h>

// the engine traps of the native build go through this pointer, see cg_syscalls.c
extern "C" void dllEntry(int (QDECL* syscallptr)(int arg, ...));

namespace
{
  /* floats cross a syscall as their bits */
  float bitsToFloat(int bits)
  {
    float value;

    std::memcpy(&value, &bits, sizeof(value));
    return value;
  }

  std::string joined(const std::vector<std::string>& lines)
  {
    std::string text;

    for (const std::string& line : lines)
    {
      text += line;
    }
    return text;
  }

  /* One world: the script files, and everything the scripts hand to the engine. */
  struct World
  {
    struct Light
    {
      vec3_t org {};
      float intensity = 0.0f;
      float r = 0.0f;
      float g = 0.0f;
      float b = 0.0f;
    };

    struct Sound
    {
      int entityNum = 0;
      sfxHandle_t handle = 0;
    };

    std::map<std::string, std::string> files;
    std::map<std::string, std::string> cvars;
    std::map<std::string, int> handles;      // shaders, models and sounds by name
    int nextHandle = 100;
    std::string openFile;                    // the file the last FS_FOpenFile gave

    std::vector<std::string> printed;        // what went to the console
    std::vector<refEntity_t> entities;       // the sprites and models of the frame
    std::vector<polyVert_t> polyVerts;       // the polys of the frame, four verts each
    std::vector<Light> lights;
    std::vector<Sound> sounds;
    std::vector<Sound> loops;

    int marks = 0;                           // the projections of the decals of the frame
    int pointContents = 0;                   // what the world is made of where a point is
    float traceFraction = 1.0f;              // what the world answers to a trace
    float floorZ = 1e9f;                     // where the floor is: far away until a test puts one
    float wallX = 1e9f;                      // where the wall is: its face, solid from there on
    float floorTile = 0.0f;                  // a floor laid in tiles this wide, with seams, instead of one brush
    bool floorPatch = false;                 // a floor that is a curved surface, a patch: it has no inside
    float floorThick = 32.0f;                // how thick the brush of the floor is
    vec3_t traceEnd {};
    vec3_t traceNormal {};
    float solidLo[3] {};                    // what is solid where a point is asked for: ...
    float solidHi[3] {};                    // ...from here to there, when solidBox is set
    bool solidBox = false;
    snapshot_t snapshot {};                 // the one the cgame looks at: nothing in it until a test puts something
    snapshot_t* savedSnap = nullptr;

    static World* self;

    // what the world changes in the cgame, to give back when it is over: the
    // tests that follow count on what was there
    struct Saved
    {
      int time = 0;
      int fxOn = 0;
      int features = 0;
      int snow = 0;
      int marks = 0;
      int killcam = 0;
      int gibs = 0;
      int blood = 0;
      vec3_t vieworg {};
    } saved;

    // a shader, a model or a sound: "missing" in the name is not there
    int handle(const char* name)
    {
      std::string key(name);

      if (!handles.count(key))
      {
        handles[key] = (key.rfind("missing", 0) == 0) ? 0 : nextHandle++;
      }
      return handles[key];
    }

    // ===== what the engine answers to a trace =====

    // How far the brushes reach, and how thick the floor and the wall are
    static constexpr float REACH = 40000.0f;
    static constexpr float THICK = 32.0f;

    // One side of a brush: outside of it is where normal * point is over dist
    struct Plane
    {
      float normal[4];
    };

    // A box on its way from one point to another, as the engine makes of mins
    // and maxs: symmetric around a point of its own, in the middle of the box
    struct Sweep
    {
      float start[3];
      float end[3];
      float low[3];                 // from the middle to the low side of the box
      float high[3];                // and to its high side
      float bounds[2][3];           // all the box goes through
      bool point;                   // a point, with no box around it
    };

    static Sweep sweepOf(const float* start, const float* end, const float* mins, const float* maxs)
    {
      Sweep sweep {};
      float middle[3];

      for (int i = 0; i < 3; i++)
      {
        middle[i] = (mins[i] + maxs[i]) * 0.5f;
        sweep.low[i] = mins[i] - middle[i];
        sweep.high[i] = maxs[i] - middle[i];
        sweep.start[i] = start[i] + middle[i];
        sweep.end[i] = end[i] + middle[i];
        if (start[i] < end[i])
        {
          sweep.bounds[0][i] = sweep.start[i] + sweep.low[i];
          sweep.bounds[1][i] = sweep.end[i] + sweep.high[i];
        }
        else
        {
          sweep.bounds[0][i] = sweep.end[i] + sweep.low[i];
          sweep.bounds[1][i] = sweep.start[i] + sweep.high[i];
        }
      }
      sweep.point = (sweep.low[0] == 0.0f && sweep.low[1] == 0.0f && sweep.low[2] == 0.0f);
      return sweep;
    }

    // How far the box is from a side of a brush where it begins and where it
    // ends, by the corner of the box that leads for that side
    static void distances(const Sweep& sweep, const Plane& side, float& d1, float& d2)
    {
      float dist = side.normal[3];

      for (int i = 0; i < 3; i++)
      {
        dist -= side.normal[i] * ((side.normal[i] < 0.0f) ? sweep.high[i] : sweep.low[i]);
      }
      d1 = DotProduct(sweep.start, side.normal) - dist;
      d2 = DotProduct(sweep.end, side.normal) - dist;
    }

    // The box on its way against one brush (CM_TraceThroughBrush of Quake3e).
    // A box that begins in front of a side and crosses it enters the brush,
    // and is stopped the sooner the sooner it does. A box that begins behind
    // a side does not hit it: so a box that only leans on the top of a floor
    // is not held by it, unless it is behind every side of the brush at once.
    static void throughBrush(trace_t& t, const Sweep& sweep, const Plane* sides, int count)
    {
      const float hair = FX_OFF_SURFACE;     // SURFACE_CLIP_EPSILON of the engine
      float enter = -1.0f;
      float leave = 1.0f;
      bool getsOut = false;
      bool startsOut = false;
      const Plane* entered = nullptr;

      for (int i = 0; i < count; i++)
      {
        float d1, d2, f;

        distances(sweep, sides[i], d1, d2);
        if (d2 > 0.0f)
        {
          getsOut = true;
        }
        if (d1 > 0.0f)
        {
          startsOut = true;
        }

        // in front of the side all the way: the brush is never met
        if (d1 > 0.0f && (d2 >= hair || d2 >= d1))
        {
          return;
        }
        // behind the side all the way: this side is not what is met
        if (d1 <= 0.0f && d2 <= 0.0f)
        {
          continue;
        }

        if (d1 > d2)
        {
          // enters
          f = (d1 - hair) / (d1 - d2);
          if (f < 0.0f)
          {
            f = 0.0f;
          }
          if (f > enter)
          {
            enter = f;
            entered = &sides[i];
          }
        }
        else
        {
          // leaves
          f = (d1 + hair) / (d1 - d2);
          if (f > 1.0f)
          {
            f = 1.0f;
          }
          if (f < leave)
          {
            leave = f;
          }
        }
      }

      if (!startsOut)
      {
        t.startsolid = qtrue;
        if (!getsOut)
        {
          t.allsolid = qtrue;
          t.fraction = 0.0f;
        }
        return;
      }
      if (enter < leave && enter > -1.0f && enter < t.fraction)
      {
        t.fraction = (enter < 0.0f) ? 0.0f : enter;
        VectorCopy(entered->normal, t.plane.normal);
      }
    }

    // The box standing still: whether it is in the brush (CM_TestBoxInBrush)
    static bool inBrush(const Sweep& sweep, const Plane* sides, int count)
    {
      for (int i = 0; i < count; i++)
      {
        float d1, d2;

        distances(sweep, sides[i], d1, d2);
        if (d1 > 0.0f)
        {
          return false;
        }
      }
      return true;
    }

    // The six sides of the brush from lo to hi
    static int sidesOfBox(Plane* sides, const float* lo, const float* hi)
    {
      int count = 0;

      for (int i = 0; i < 3; i++)
      {
        Plane& below = sides[count++];
        Plane& above = sides[count++];

        VectorClear(below.normal);
        VectorClear(above.normal);
        below.normal[i] = -1.0f;
        below.normal[3] = -lo[i];       // outside is under lo
        above.normal[i] = 1.0f;
        above.normal[3] = hi[i];        // or over hi
      }
      return count;
    }

    // whether the way of the box is anywhere near the brush from lo to hi
    static bool nearBox(const Sweep& sweep, const float* lo, const float* hi)
    {
      for (int i = 0; i < 3; i++)
      {
        if (sweep.bounds[1][i] < lo[i] || sweep.bounds[0][i] > hi[i])
        {
          return false;
        }
      }
      return true;
    }

    // the box against the brush from lo to hi: on its way, or standing still
    static void againstBrush(trace_t& t, const Sweep& sweep, bool moving, const float* lo, const float* hi)
    {
      Plane sides[6];

      if (!nearBox(sweep, lo, hi))
      {
        return;
      }
      sidesOfBox(sides, lo, hi);
      if (moving)
      {
        throughBrush(t, sweep, sides, 6);
      }
      else if (inBrush(sweep, sides, 6))
      {
        t.allsolid = t.startsolid = qtrue;
        t.fraction = 0.0f;
      }
    }

    // A curved surface, a patch, has no inside: here its one facet is the
    // whole floor, seen from above. Only a box that is in front of it where
    // the box begins hits it. One that begins behind it, half through it,
    // goes on: nothing holds it (CM_TraceThroughPatchCollide)
    static void againstPatch(trace_t& t, const Sweep& sweep, bool moving, float at)
    {
      const float hair = FX_OFF_SURFACE;
      Plane up;
      float d1, d2, f;

      VectorClear(up.normal);
      up.normal[2] = 1.0f;
      up.normal[3] = at;
      distances(sweep, up, d1, d2);

      if (!moving)
      {
        // standing still: a point is never in a patch, a box that reaches through it is in solid
        if (!sweep.point && d1 <= 0.0f)
        {
          t.allsolid = t.startsolid = qtrue;
          t.fraction = 0.0f;
        }
        return;
      }
      if (d1 > 0.0f && (d2 >= hair || d2 >= d1))
      {
        return;
      }
      if (d1 <= 0.0f && d2 <= 0.0f)
      {
        return;
      }
      if (d1 > d2)
      {
        f = (d1 - hair) / (d1 - d2);
        if (f < 0.0f)
        {
          f = 0.0f;
        }
        if (f < t.fraction)
        {
          t.fraction = f;
          VectorCopy(up.normal, t.plane.normal);
        }
      }
    }

    // What the engine answers to a box traced from start to end in this world
    // (CM_Trace of Quake3e): against the floor, the wall, and what a test scripts.
    void trace(trace_t& t, const float* start, const float* end, const float* mins, const float* maxs) const
    {
      const Sweep sweep = sweepOf(start, end, mins, maxs);
      const bool moving = (start[0] != end[0] || start[1] != end[1] || start[2] != end[2]);
      float lo[3];
      float hi[3];

      // it goes the whole way until a brush shows otherwise
      t.fraction = 1.0f;

      if (floorZ < 1e8f)
      {
        if (floorPatch)
        {
          againstPatch(t, sweep, moving, floorZ);
        }
        else if (floorTile > 0.0f)
        {
          // tiles from the zero of the map on, as wide as floorTile: those the box may touch
          const float from[2] = {floorf(sweep.bounds[0][0] / floorTile), floorf(sweep.bounds[0][1] / floorTile)};
          const float to[2] = {floorf(sweep.bounds[1][0] / floorTile), floorf(sweep.bounds[1][1] / floorTile)};

          for (float x = from[0]; x <= to[0]; x += 1.0f)
          {
            for (float y = from[1]; y <= to[1]; y += 1.0f)
            {
              VectorSet(lo, x * floorTile, y * floorTile, floorZ - floorThick);
              VectorSet(hi, (x + 1.0f) * floorTile, (y + 1.0f) * floorTile, floorZ);
              againstBrush(t, sweep, moving, lo, hi);
            }
          }
        }
        else
        {
          VectorSet(lo, -REACH, -REACH, floorZ - floorThick);
          VectorSet(hi, REACH, REACH, floorZ);
          againstBrush(t, sweep, moving, lo, hi);
        }
      }

      if (wallX < 1e8f)
      {
        VectorSet(lo, wallX, -REACH, -REACH);
        VectorSet(hi, wallX + THICK, REACH, REACH);
        againstBrush(t, sweep, moving, lo, hi);
      }

      if (t.allsolid)
      {
        VectorCopy(start, t.endpos);
      }
      else if (t.fraction == 1.0f)
      {
        // nothing was met: what the test scripted, or else the way's end
        t.fraction = traceFraction;
        if (traceFraction >= 1.0f)
        {
          VectorCopy(end, t.endpos);
        }
        else
        {
          VectorCopy(traceEnd, t.endpos);
          VectorCopy(traceNormal, t.plane.normal);
        }
      }
      else
      {
        VectorSubtract(end, start, t.endpos);
        VectorScale(t.endpos, t.fraction, t.endpos);
        VectorAdd(start, t.endpos, t.endpos);
      }
    }

    static fxParent_t parentAt(float x, float y, float z)
    {
      fxParent_t parent {};

      parent.flags = FXP_ORIGIN;
      VectorSet(parent.origin, x, y, z);
      return parent;
    }

    // scripts: what is in scripts/fx_weapons.fx; playerScripts: scripts/fx_player.fx
    explicit World(const std::string& scripts, const std::string& playerScripts = std::string())
    {
      self = this;
      dllEntry(&syscall);
      files["scripts/fx_weapons.fx"] = scripts;
      if (!playerScripts.empty())
      {
        files["scripts/fx_player.fx"] = playerScripts;
      }

      saved.time = cg.time;
      saved.fxOn = cg_fx.integer;
      saved.features = cgs.beFeaturesEnabled;
      saved.snow = cg_snow.integer;
      saved.marks = cg_addMarks.integer;
      saved.killcam = cg_killcamState;
      saved.gibs = cg_gibs.integer;
      saved.blood = com_blood.integer;
      savedSnap = cg.snap;
      VectorCopy(cg.refdef.vieworg, saved.vieworg);

      cg_fx.integer = 1;
      cgs.beFeaturesEnabled = CG_BE_FX | CG_BE_TEAM_FOE_WH;
      cg_snow.integer = 0;
      cg_addMarks.integer = 1;
      cg_killcamState = CG_KILLCAM_OFF;
      // nothing is registered in a test: the cvars are 0 until set. With gibs
      // and blood off no script makes pieces, as the built-in ones make none
      cg_gibs.integer = 1;
      com_blood.integer = 1;
      VectorSet(cg.refdef.vieworg, 0, 0, 0);
      // the hooks of a body torn apart read the snapshot the gibbing came with
      snapshot = snapshot_t {};
      cg.snap = &snapshot;

      // no CG_InitMarkPolys: the mark pool is not ours to set up, and with no
      // fragments from the world a decal never takes one
      FX_Init();
    }

    ~World()
    {
      cg.time = saved.time;
      cg_fx.integer = saved.fxOn;
      cgs.beFeaturesEnabled = saved.features;
      cg_snow.integer = saved.snow;
      cg_addMarks.integer = saved.marks;
      cg_killcamState = saved.killcam;
      cg_gibs.integer = saved.gibs;
      com_blood.integer = saved.blood;
      cg.snap = savedSnap;
      VectorCopy(saved.vieworg, cg.refdef.vieworg);
    }

    fxHandle_t script(const char* name)
    {
      return FX_Register(name);
    }

    // A frame begins, and its scene is built: what lives already is drawn, and
    // what the scripts hand to the engine is collected from now on. As in
    // CG_DrawActiveFrame.
    void begin(int time)
    {
      cg.time = time;
      entities.clear();
      polyVerts.clear();
      lights.clear();
      sounds.clear();
      loops.clear();
      marks = 0;
      FX_FrameBegin(time);
      FX_FrameRun();
    }

    void end()
    {
      FX_FrameEnd();
    }

    // a frame in which the script is run once, for its key
    void frame(fxHandle_t handle, int time, const fxParent_t& parent, const void* key = nullptr)
    {
      begin(time);
      FX_Run(handle, &parent, key);
      end();
    }

    // a frame in which nothing new is born
    void frame(int time)
    {
      begin(time);
      end();
    }

    size_t polys() const
    {
      return polyVerts.size() / 4;
    }

    static int QDECL syscall(int arg, ...);
  };

  World* World::self = nullptr;

  int QDECL World::syscall(int arg, ...)
  {
    World& world = *self;
    va_list ap;
    int result = 0;

    va_start(ap, arg);

    switch (arg)
    {
    case CG_PRINT:
      world.printed.push_back(va_arg(ap, const char*));
      break;

    case CG_CVAR_VARIABLESTRINGBUFFER:
    {
      const char* name = va_arg(ap, const char*);
      char* buffer = va_arg(ap, char*);
      int size = va_arg(ap, int);
      auto found = world.cvars.find(name);

      Q_strncpyz(buffer, found == world.cvars.end() ? "" : found->second.c_str(), size);
      break;
    }

    case CG_FS_FOPENFILE:
    {
      const char* name = va_arg(ap, const char*);
      fileHandle_t* file = va_arg(ap, fileHandle_t*);

      va_arg(ap, int);
      auto found = world.files.find(name);
      if (found == world.files.end())
      {
        *file = 0;
        result = -1;
      }
      else
      {
        *file = 1;
        world.openFile = name;
        result = static_cast<int>(found->second.size());
      }
      break;
    }

    case CG_FS_READ:
    {
      char* buffer = va_arg(ap, char*);
      int length = va_arg(ap, int);

      va_arg(ap, int);
      std::memcpy(buffer, world.files[world.openFile].data(), static_cast<size_t>(length));
      break;
    }

    case CG_FS_FCLOSEFILE:
      va_arg(ap, int);
      break;

    case CG_R_REGISTERSHADER:
    case CG_R_REGISTERMODEL:
      result = world.handle(va_arg(ap, const char*));
      break;

    case CG_S_REGISTERSOUND:
      result = world.handle(va_arg(ap, const char*));
      va_arg(ap, int);
      break;

    case CG_R_ADDREFENTITYTOSCENE:
      world.entities.push_back(*va_arg(ap, const refEntity_t*));
      break;

    case CG_R_ADDPOLYTOSCENE:
    case CG_R_ADDPOLYSTOSCENE:
    {
      va_arg(ap, int);
      int numVerts = va_arg(ap, int);
      const polyVert_t* verts = va_arg(ap, const polyVert_t*);
      int numPolys = (arg == CG_R_ADDPOLYSTOSCENE) ? va_arg(ap, int) : 1;

      world.polyVerts.insert(world.polyVerts.end(), verts, verts + numVerts * numPolys);
      break;
    }

    case CG_R_ADDLIGHTTOSCENE:
    {
      const float* org = va_arg(ap, const float*);
      Light light;

      VectorCopy(org, light.org);
      light.intensity = bitsToFloat(va_arg(ap, int));
      light.r = bitsToFloat(va_arg(ap, int));
      light.g = bitsToFloat(va_arg(ap, int));
      light.b = bitsToFloat(va_arg(ap, int));
      world.lights.push_back(light);
      break;
    }

    case CG_CM_POINTCONTENTS:
    {
      const float* point = va_arg(ap, const float*);

      va_arg(ap, int);
      result = world.pointContents;
      if (world.solidBox)
      {
        bool inside = true;

        for (int i = 0; i < 3; i++)
        {
          inside = inside && point[i] >= world.solidLo[i] && point[i] <= world.solidHi[i];
        }
        if (inside)
        {
          result |= CONTENTS_SOLID;
        }
      }
      break;
    }

    case CG_CM_BOXTRACE:
    {
      trace_t* trace = va_arg(ap, trace_t*);
      const float* start = va_arg(ap, const float*);
      const float* end = va_arg(ap, const float*);
      const float* mins = va_arg(ap, const float*);
      const float* maxs = va_arg(ap, const float*);

      va_arg(ap, int);
      va_arg(ap, int);

      *trace = trace_t {};
      // a point has no box: the engine takes none given for none at all
      world.trace(*trace, start, end, mins ? mins : vec3_origin, maxs ? maxs : vec3_origin);
      break;
    }

    case CG_CM_MARKFRAGMENTS:
      va_arg(ap, int);
      va_arg(ap, const float*);
      va_arg(ap, const float*);
      va_arg(ap, int);
      va_arg(ap, float*);
      va_arg(ap, int);
      va_arg(ap, void*);
      world.marks++;
      break;

    case CG_S_STARTSOUND:
    {
      Sound sound;

      va_arg(ap, const float*);
      sound.entityNum = va_arg(ap, int);
      va_arg(ap, int);
      sound.handle = va_arg(ap, int);
      world.sounds.push_back(sound);
      break;
    }

    case CG_S_ADDLOOPINGSOUND:
    {
      Sound sound;

      sound.entityNum = va_arg(ap, int);
      va_arg(ap, const float*);
      va_arg(ap, const float*);
      sound.handle = va_arg(ap, int);
      world.loops.push_back(sound);
      break;
    }

    default:
      va_end(ap);
      FAIL("fx: unexpected syscall " << arg);
    }

    va_end(ap);
    return result;
  }

  // what a script makes of an expression: the size it gives its light
  float sizeOf(const std::string& expression)
  {
    World world("t {\nsize " + expression + "\nlight\n}");
    fxHandle_t t = world.script("t");

    INFO(joined(world.printed));
    REQUIRE(FX_Active(t));
    fxParent_t origin = World::parentAt(0, 0, 0);

    world.begin(1000);
    FX_Run(t, &origin, nullptr);
    REQUIRE(world.lights.size() == 1);
    return world.lights[0].intensity;
  }
}

TEST_CASE("fx: the math of a script", "[cgame][fx]")
{
  struct
  {
    const char* expression;
    float value;
  } cases[] = {
    {"1 + 2 * 3", 7.0f},
    {"2 * 3 + 1", 7.0f},
    {"10 / 2 / 5", 1.0f},          // from left to right
    {"1 + 2 * 3 - 4", 3.0f},
    {"(1 + 2) * 3", 9.0f},
    {"-3 + 5", 2.0f},
    {"2 * -3", -6.0f},
    {"sin(90)", 1.0f},
    {"cos(180)", -1.0f},
    {"wave(0.25)", 1.0f},
    {"sqrt(16)", 4.0f},
    {"floor(2.7)", 2.0f},
    {"ceil(2.1)", 3.0f},
    {"clip(1.5)", 1.0f},
    {"clip(-1)", 0.0f},
    {"(2 < 3)", 1.0f},
    {"(3 < 2)", 0.0f},
    {"(2 = 2)", 1.0f},
    {"(2 != 3)", 1.0f},
    {"(2 == 3)", 0.0f},
    {"(3 <= 3)", 1.0f},
    {"(3 >= 4)", 0.0f},
    {"(2 ! 3)", 1.0f},
    {"(1 && 0)", 0.0f},
    {"(0 || 2)", 1.0f},
    {"(2 >= 2) & (1 > 2)", 0.0f},
    {"0.5 + 0.25", 0.75f},
    {"pi", 3.14159f},
  };

  for (const auto& item : cases)
  {
    INFO(item.expression);
    CHECK(sizeOf(item.expression) == Catch::Approx(item.value).margin(1e-4f));
  }

  // a die from 0 up to, not including, 1
  for (int i = 0; i < 8; i++)
  {
    float value = sizeOf("rand");

    CHECK((value >= 0.0f && value < 1.0f));
  }
  for (int i = 0; i < 8; i++)
  {
    float value = sizeOf("crand");

    CHECK((value > -1.0f && value <= 1.0f));
  }
}

TEST_CASE("fx: the parent, the stack, and a cvar", "[cgame][fx]")
{
  World world("p {\nsize parentsize * 2\nlight\n}"
              "v {\ncopy parentOrigin v0\nsize v00\nlight\n}"
              "c {\npushParent color2\npop color\nlight\n}"
              "cv {\nsize my_cvar * 2\nlight\n}");
  fxHandle_t p = world.script("p");
  fxHandle_t v = world.script("v");
  fxHandle_t c = world.script("c");
  fxHandle_t cv = world.script("cv");
  fxParent_t parent = World::parentAt(5, 6, 7);

  INFO(joined(world.printed));
  REQUIRE(FX_Active(p));
  REQUIRE(FX_Active(v));
  REQUIRE(FX_Active(c));
  REQUIRE(FX_Active(cv));

  parent.flags |= FXP_SIZE;
  parent.size = 3;
  parent.color2[0] = 64;
  parent.color2[1] = 128;
  parent.color2[2] = 192;
  parent.color2[3] = 255;
  world.cvars["my_cvar"] = "2.5";

  world.begin(1000);
  FX_Run(p, &parent, nullptr);
  FX_Run(v, &parent, nullptr);
  FX_Run(c, &parent, nullptr);
  FX_Run(cv, &parent, nullptr);
  world.end();

  REQUIRE(world.lights.size() == 4);
  CHECK(world.lights[0].intensity == Catch::Approx(6.0f));
  CHECK(world.lights[1].intensity == Catch::Approx(5.0f));
  CHECK(world.lights[2].r == Catch::Approx(64.0f / 255).margin(1e-4f));
  CHECK(world.lights[2].g == Catch::Approx(128.0f / 255).margin(1e-4f));
  CHECK(world.lights[2].b == Catch::Approx(192.0f / 255).margin(1e-4f));
  CHECK(world.lights[3].intensity == Catch::Approx(5.0f));

  // a cvar is read again with every frame
  world.cvars["my_cvar"] = "4";
  world.frame(cv, 1100, parent);
  CHECK(world.lights.size() == 1);
  CHECK(world.lights[0].intensity == Catch::Approx(8.0f));
}

TEST_CASE("fx: a sprite and its flags", "[cgame][fx]")
{
  World world("s {\nsize 10\nsprite\n}"
              "w {\nsprite wallhack\n}"
              "f {\nsprite firstPerson thirdPerson shadow\n}");
  fxHandle_t s = world.script("s");
  fxHandle_t w = world.script("w");
  fxHandle_t f = world.script("f");
  fxParent_t parent = World::parentAt(1, 2, 3);

  INFO(joined(world.printed));
  REQUIRE(FX_Active(s));
  REQUIRE(FX_Active(w));
  REQUIRE(FX_Active(f));

  world.begin(1000);
  FX_Run(s, &parent, nullptr);
  FX_Run(w, &parent, nullptr);
  FX_Run(f, &parent, nullptr);
  world.end();

  REQUIRE(world.entities.size() == 3);
  CHECK(world.entities[0].reType == RT_SPRITE);
  CHECK(world.entities[0].radius == Catch::Approx(10.0f));
  CHECK(world.entities[0].renderfx == RF_NOSHADOW);
  CHECK(world.entities[0].origin[2] == Catch::Approx(3.0f));
  CHECK(world.entities[0].shaderRGBA[0] == 255);
  CHECK(world.entities[0].shaderRGBA[3] == 255);

  // wallhack is the depth hack of the x-ray, and only where the x-ray is allowed
  CHECK(world.entities[1].renderfx == (RF_NOSHADOW | RF_DEPTHHACK));
  CHECK(world.entities[2].renderfx == (RF_FIRST_PERSON | RF_THIRD_PERSON));

  world.begin(1100);
  cgs.beFeaturesEnabled = CG_BE_FX;
  FX_Run(w, &parent, nullptr);
  world.end();
  CHECK(world.entities.size() == 1);
  CHECK(world.entities[0].renderfx == RF_NOSHADOW);
}

TEST_CASE("fx: a particle lives its life", "[cgame][fx]")
{
  World world("e {\ncolor 1 0 0\nsize 3\nemitter 1 {\nalphaFade 0\nsprite\n}\n}");
  fxHandle_t e = world.script("e");
  fxParent_t origin = World::parentAt(0, 0, 0);

  INFO(joined(world.printed));
  REQUIRE(FX_Active(e));

  // born this frame, run at once: whole
  world.frame(e, 1000, origin);
  REQUIRE(world.entities.size() == 1);
  CHECK(world.entities[0].reType == RT_SPRITE);
  CHECK(world.entities[0].shaderRGBA[0] == 255);
  CHECK(world.entities[0].shaderRGBA[1] == 0);
  CHECK(world.entities[0].radius == Catch::Approx(3.0f));

  // half its life over: half transparent, still what its script gave it
  world.frame(1500);
  REQUIRE(world.entities.size() == 1);
  CHECK(world.entities[0].shaderRGBA[3] == Catch::Approx(127.0f).margin(1.5f));
  CHECK(world.entities[0].shaderRGBA[0] == 255);
  CHECK(world.entities[0].radius == Catch::Approx(3.0f));

  // over: gone, and its memory with it
  world.frame(2000);
  CHECK(world.entities.empty());
  world.frame(2100);
  CHECK(fx.last.entityCount == 0);
}

TEST_CASE("fx: a particle grows with its life", "[cgame][fx]")
{
  World world("g {\nemitter 1 {\nsize 10 + lerp * 10\nsprite\n}\n}");
  fxHandle_t g = world.script("g");
  fxParent_t origin = World::parentAt(0, 0, 0);

  INFO(joined(world.printed));
  REQUIRE(FX_Active(g));

  world.frame(g, 1000, origin);
  REQUIRE(world.entities.size() == 1);
  CHECK(world.entities[0].radius == Catch::Approx(10.0f));

  world.frame(1500);
  REQUIRE(world.entities.size() == 1);
  CHECK(world.entities[0].radius == Catch::Approx(15.0f));
}

TEST_CASE("fx: repeat and loop", "[cgame][fx]")
{
  World world("r {\nrepeat 5 {\nemitter 1 {\nsprite\n}\n}\n}"
              "rl {\nrepeat 4 {\nsize loop * 4\nlight\n}\n}"
              "rb {\nrepeat 0 {\nlight\n}\n}");
  fxHandle_t r = world.script("r");
  fxHandle_t rl = world.script("rl");
  fxHandle_t rb = world.script("rb");
  fxParent_t origin = World::parentAt(0, 0, 0);

  INFO(joined(world.printed));
  REQUIRE(FX_Active(r));
  REQUIRE(FX_Active(rl));
  REQUIRE(FX_Active(rb));

  world.frame(r, 1000, origin);
  CHECK(world.entities.size() == 5);

  world.frame(rl, 1100, origin);
  REQUIRE(world.lights.size() == 4);
  for (int i = 0; i < 4; i++)
  {
    CHECK(world.lights[i].intensity == Catch::Approx(static_cast<float>(i)));
  }

  world.frame(rb, 1200, origin);
  CHECK(world.lights.empty());
}

TEST_CASE("fx: if, elif, else", "[cgame][fx]")
{
  World world("a {\nif 0 {\nsize 1\n} elif 1 {\nsize 2\n} else {\nsize 3\n}\nlight\n}"
              "b {\nif 0 {\nsize 1\n} elif 0 {\nsize 2\n} else {\nsize 3\n}\nlight\n}"
              "c {\nif 1 {\nsize 4\n}\nlight\n}"
              "d {\nif (2 > 3) {\nsize 4\n}\nlight\n}");
  fxHandle_t a = world.script("a");
  fxHandle_t b = world.script("b");
  fxHandle_t c = world.script("c");
  fxHandle_t d = world.script("d");
  fxParent_t origin = World::parentAt(0, 0, 0);

  INFO(joined(world.printed));
  REQUIRE(FX_Active(a));
  REQUIRE(FX_Active(b));
  REQUIRE(FX_Active(c));
  REQUIRE(FX_Active(d));

  world.frame(a, 1000, origin);
  CHECK(world.lights.size() == 1);
  CHECK(world.lights[0].intensity == Catch::Approx(2.0f));

  world.frame(b, 1100, origin);
  CHECK(world.lights.size() == 1);
  CHECK(world.lights[0].intensity == Catch::Approx(3.0f));

  world.frame(c, 1200, origin);
  CHECK(world.lights.size() == 1);
  CHECK(world.lights[0].intensity == Catch::Approx(4.0f));

  // the test is false, there is no else: the size stays what it was
  world.frame(d, 1300, origin);
  CHECK(world.lights.size() == 1);
  CHECK(world.lights[0].intensity == Catch::Approx(1.0f));
}

TEST_CASE("fx: once and interval keep to their key", "[cgame][fx]")
{
  World world("o {\nonce {\nsize 7\nlight\n}\n}"
              "iv {\ninterval 0.1 {\nsize 5\nlight\n}\n}");
  fxHandle_t o = world.script("o");
  fxHandle_t iv = world.script("iv");
  fxParent_t origin = World::parentAt(0, 0, 0);
  int key = 0;
  int otherKey = 0;

  INFO(joined(world.printed));
  REQUIRE(FX_Active(o));
  REQUIRE(FX_Active(iv));

  world.frame(o, 1000, origin, &key);
  CHECK(world.lights.size() == 1);
  world.frame(o, 1100, origin, &key);
  CHECK(world.lights.empty());
  // another key is another once
  world.frame(o, 1200, origin, &otherKey);
  CHECK(world.lights.size() == 1);

  world.frame(iv, 1000, origin, &key);
  CHECK(world.lights.size() == 1);
  world.frame(iv, 1050, origin, &key);
  CHECK(world.lights.empty());
  world.frame(iv, 1100, origin, &key);
  CHECK(world.lights.size() == 1);
  // two steps were missed: both are made up, in a frame no longer than a step
  world.frame(iv, 1300, origin, &key);
  CHECK(world.lights.size() == 2);
  world.frame(iv, 1500, origin, &key);
  CHECK(world.lights.size() == 2);
}

// An interval holds for a script that does not come every frame too: a shaft
// the server tells of comes with its events only, every fourth frame. What
// went by while the script did not come is not made up in one frame.
TEST_CASE("fx: an interval holds for a script that does not come every frame", "[cgame][fx]")
{
  World world("iv {\ninterval 0.04 {\nsize 5\nlight\n}\n}");
  const fxHandle_t iv = world.script("iv");
  const fxParent_t origin = World::parentAt(0, 0, 0);
  int key = 0;

  // the script at one time: how many lights its interval made there
  const auto at = [&](int time)
  {
    world.frame(iv, time, origin, &key);
    return (int)world.lights.size();
  };
  // frames in which the script does not come, up to a time
  const auto away = [&](int from, int to)
  {
    for (int time = from; time < to; time += 8)
    {
      world.frame(time);
    }
  };

  INFO(joined(world.printed));
  REQUIRE(FX_Active(iv));

  // every frame, eight milliseconds: twenty-five times in a second
  int everyFrame = 0;

  for (int time = 1000; time < 2000; time += 8)
  {
    everyFrame += at(time);
  }
  CHECK(everyFrame == 25);

  // every fourth frame, as what the server tells of comes: as often all the same
  int everyFourth = 0;

  for (int time = 2000; time < 3000; time += 32)
  {
    everyFourth += at(time);
    away(time + 8, time + 32);
  }
  CHECK(everyFourth >= 24);
  CHECK(everyFourth <= 26);

  // away for a while, and back before the interval has waited long enough to be
  // forgotten: one step is done, not the three that went by, and from there
  // its time starts again
  FX_Reset();
  CHECK(at(4000) == 1);
  away(4008, 4128);
  CHECK(at(4128) == 1);
  CHECK(at(4136) == 0);
  CHECK(at(4168) == 1);

  // away for longer than that: forgotten, and so it begins again, with one
  FX_Reset();
  CHECK(at(5000) == 1);
  away(5008, 5400);
  CHECK(at(5400) == 1);
  CHECK(at(5408) == 0);
}

TEST_CASE("fx: distance drops one every so many units", "[cgame][fx]")
{
  World world("d {\ndistance 10 {\nemitter 1 {\nsprite\n}\n}\n}");
  fxHandle_t d = world.script("d");
  int key = 0;

  INFO(joined(world.printed));
  REQUIRE(FX_Active(d));

  // the first frame only remembers where it is
  world.frame(d, 1000, World::parentAt(0, 0, 0), &key);
  CHECK(world.entities.empty());

  // 25 units on: one at 10 and one at 20; they live a second
  world.frame(d, 1100, World::parentAt(25, 0, 0), &key);
  CHECK(world.entities.size() == 2);

  // the 5 that were left and 5 more make one more
  world.frame(d, 1200, World::parentAt(30, 0, 0), &key);
  CHECK(world.entities.size() == 3);

  world.frame(d, 1300, World::parentAt(30, 0, 0), &key);
  CHECK(world.entities.size() == 3);

  // standing still: nothing new, and the old ones die
  world.frame(d, 2300, World::parentAt(30, 0, 0), &key);
  CHECK(world.entities.empty());
}

TEST_CASE("fx: beams, rings, quads and sparks are polys", "[cgame][fx]")
{
  World world("b {\nsize 4\nbeam\n}"
              "b45 {\nsize 4\nrotate 45\nbeam\n}"
              "rg {\nsize 5\nwidth 10\nrings\n}"
              "q {\nsize 5\nquad\n}"
              "sp {\nsize 10\nwidth 2\nspark\n}");
  fxHandle_t b = world.script("b");
  fxHandle_t b45 = world.script("b45");
  fxHandle_t rg = world.script("rg");
  fxHandle_t q = world.script("q");
  fxHandle_t sp = world.script("sp");
  fxParent_t parent = World::parentAt(0, 0, -100);

  INFO(joined(world.printed));
  REQUIRE(FX_Active(b));
  REQUIRE(FX_Active(b45));
  REQUIRE(FX_Active(rg));
  REQUIRE(FX_Active(q));
  REQUIRE(FX_Active(sp));

  parent.flags |= FXP_DIR | FXP_VELOCITY;
  VectorSet(parent.dir, 25, 0, 0);
  VectorSet(parent.velocity, 0, 0, -50);

  world.frame(b, 1000, parent);
  CHECK(world.polys() == 1);
  REQUIRE(world.polyVerts.size() == 4);
  // from the origin along dir, as wide as the size, flat to the eye
  for (const polyVert_t& vert : world.polyVerts)
  {
    CHECK(vert.xyz[2] == Catch::Approx(-100.0f).margin(1e-3f));
  }
  CHECK(std::abs(world.polyVerts[0].xyz[1]) == Catch::Approx(2.0f).margin(1e-3f));
  CHECK(world.polyVerts[1].xyz[1] == Catch::Approx(-world.polyVerts[0].xyz[1]).margin(1e-3f));
  CHECK(world.polyVerts[2].xyz[0] == Catch::Approx(25.0f).margin(1e-3f));
  CHECK(world.polyVerts[0].modulate[0] == 255);

  // turned by 45 degrees: the planes at 0, 45, 90, 135 and 180 degrees
  world.frame(b45, 1100, parent);
  CHECK(world.polys() == 5);

  // one square every 10 units over 25: three
  world.frame(rg, 1200, parent);
  CHECK(world.polys() == 3);

  world.frame(q, 1300, parent);
  CHECK(world.polys() == 1);

  world.frame(sp, 1400, parent);
  CHECK(world.polys() == 1);
}

TEST_CASE("fx: a decal is a mark", "[cgame][fx]")
{
  World world("dc {\nsize 8\ndecal alpha\n}");
  fxHandle_t dc = world.script("dc");
  fxParent_t parent = World::parentAt(0, 0, 10);

  INFO(joined(world.printed));
  REQUIRE(FX_Active(dc));

  parent.flags |= FXP_DIR;
  VectorSet(parent.dir, 0, 0, 1);

  world.frame(dc, 1000, parent);
  CHECK(world.marks == 1);

  // with the marks off, there is nothing to project on
  cg_addMarks.integer = 0;
  world.frame(dc, 1100, parent);
  CHECK(world.marks == 0);
}

TEST_CASE("fx: sounds", "[cgame][fx]")
{
  World world("snd {\nsound sound/test.wav\n}"
              "slist {\nsoundList {\nsound/test.wav\nsound/other.wav\n}\n}"
              "loop {\nloopSound sound/fly.wav\n}"
              "bad {\nsound missing.wav\n}");
  fxHandle_t snd = world.script("snd");
  fxHandle_t slist = world.script("slist");
  fxHandle_t loop = world.script("loop");
  fxHandle_t bad = world.script("bad");
  fxParent_t parent = World::parentAt(0, 0, 0);

  INFO(joined(world.printed));
  REQUIRE(FX_Active(snd));
  REQUIRE(FX_Active(slist));
  REQUIRE(FX_Active(loop));
  CHECK_FALSE(FX_Active(bad));
  CHECK(joined(world.printed).find("missing.wav") != std::string::npos);

  int test = world.handle("sound/test.wav");
  int other = world.handle("sound/other.wav");
  int fly = world.handle("sound/fly.wav");

  world.begin(1000);
  FX_Run(snd, &parent, nullptr);
  world.end();
  REQUIRE(world.sounds.size() == 1);
  CHECK(world.sounds[0].handle == test);

  world.frame(slist, 1100, parent);
  REQUIRE(world.sounds.size() == 1);
  CHECK((world.sounds[0].handle == test || world.sounds[0].handle == other));

  // a loop sound is the entity's: without an entity there is silence
  world.frame(loop, 1200, parent);
  CHECK(world.loops.empty());
  parent.flags |= FXP_ENTITYNUM;
  parent.entityNum = 7;
  world.frame(loop, 1300, parent);
  REQUIRE(world.loops.size() == 1);
  CHECK(world.loops[0].handle == fly);
  CHECK(world.loops[0].entityNum == 7);
}

TEST_CASE("fx: scripts that call each other", "[cgame][fx]")
{
  World world("x {\nsize 2\nlight\n}"
              "y {\nscript x\nsize 3\nlight\n}"
              "loop1 {\nscript loop2\n}\n"
              "loop2 {\nscript loop1\n}\n"
              "gone {\nscript nowhere\n}");
  fxHandle_t x = world.script("x");
  fxHandle_t y = world.script("y");
  fxParent_t origin = World::parentAt(0, 0, 0);

  INFO(joined(world.printed));
  REQUIRE(FX_Active(x));
  REQUIRE(FX_Active(y));

  world.frame(y, 1000, origin);
  REQUIRE(world.lights.size() == 2);
  CHECK(world.lights[0].intensity == Catch::Approx(2.0f));
  CHECK(world.lights[1].intensity == Catch::Approx(3.0f));

  // a script that calls itself, or one that is not there, compiles to nothing
  CHECK(world.script("loop1") == 0);
  CHECK(world.script("loop2") == 0);
  CHECK(world.script("gone") == 0);
  CHECK_FALSE(FX_Active(0));
  CHECK_FALSE(FX_Active(9999));
}

TEST_CASE("fx: a broken script leaves the others alone", "[cgame][fx]")
{
  World world("bad {\nnosuchcommand\n}\n"
              "good {\nlight\n}");
  fxHandle_t good = world.script("good");

  INFO(joined(world.printed));
  CHECK(world.script("bad") == 0);
  CHECK(world.script("nosuchcommand") == 0);
  REQUIRE(FX_Active(good));

  world.frame(good, 1000, World::parentAt(0, 0, 0));
  CHECK(world.lights.size() == 1);

  std::string printed = joined(world.printed);
  CHECK(printed.find("nosuchcommand") != std::string::npos);
  CHECK(printed.find("line 2") != std::string::npos);

  // a brace that never closes: as in q3mme, the file ends there for the reader
  World cut("good {\nlight\n}\n"
            "unclosed {\nsize 1\n");
  CHECK(FX_Active(cut.script("good")));
  CHECK(cut.script("unclosed") == 0);
  printed = joined(cut.printed);
  CHECK(printed.find("the } of unclosed is missing") != std::string::npos);
}

// However much a script makes, there are never more particles alive than can
// be drawn at the cost of a frame. What is not born is not a loss to the
// frame after, and when particles die their number is free again.
TEST_CASE("fx: too many particles", "[cgame][fx]")
{
  World world("many {\nrepeat 2000 {\nemitter 100 {\nsprite\n}\n}\n}\n"
              "few {\nrepeat 10 {\nemitter 0.2 {\nsprite\n}\n}\n}\n"
              "one {\nlight\n}");
  fxHandle_t many = world.script("many");
  fxHandle_t few = world.script("few");
  fxHandle_t one = world.script("one");
  fxParent_t origin = World::parentAt(0, 0, 0);

  INFO(joined(world.printed));
  REQUIRE(FX_Active(many));
  REQUIRE(FX_Active(few));
  REQUIRE(FX_Active(one));

  // 2000 particles a frame, each living 100 seconds: only the first thousand are born
  const int warned = fx.warned;
  world.frame(many, 1000, origin);
  CHECK(fx.warned > warned);
  CHECK(fx.entityLive == FX_MAX_ENTITIES);
  CHECK(joined(world.printed).find("particles are alive already") != std::string::npos);

  world.frame(many, 1010, origin);
  CHECK(fx.entityLive == FX_MAX_ENTITIES);

  // a world made new is empty, and what asks for little is not held back
  FX_Reset();
  CHECK(fx.entityLive == 0);

  const int warnedFew = fx.warned;
  world.frame(few, 2000, origin);
  CHECK(fx.entityLive == 10);
  CHECK(fx.warned == warnedFew);

  // and once they are over, their number is theirs again
  world.frame(2260);
  CHECK(fx.entityLive == 0);
  world.frame(one, 2270, origin);
  CHECK(world.lights.size() == 1);
}

TEST_CASE("fx: time going back drops every particle", "[cgame][fx]")
{
  World world("e {\nemitter 10 {\nsprite\n}\n}");
  fxHandle_t e = world.script("e");

  INFO(joined(world.printed));
  REQUIRE(FX_Active(e));

  world.frame(e, 1000, World::parentAt(0, 0, 0));
  CHECK(world.entities.size() == 1);

  // a demo wound back: nothing is where it was
  world.frame(600);
  CHECK(world.entities.empty());
  world.frame(1600);
  CHECK(world.entities.empty());
}

TEST_CASE("fx: the switch", "[cgame][fx]")
{
  World world("e {\nemitter 10 {\nsprite\n}\n}");
  fxHandle_t e = world.script("e");

  INFO(joined(world.printed));
  REQUIRE(FX_Active(e));

  world.frame(e, 1000, World::parentAt(0, 0, 0));
  CHECK(world.entities.size() == 1);

  // cg_fx 0, or be_enabled 0: the scripts do not run, and what lives goes
  cg_fx.integer = 0;
  CHECK_FALSE(FX_Active(e));
  world.frame(1100);
  CHECK(world.entities.empty());
  world.frame(e, 1200, World::parentAt(0, 0, 0));
  CHECK(world.entities.empty());

  cg_fx.integer = 1;
  cgs.beFeaturesEnabled = 0;
  CHECK_FALSE(FX_Active(e));
  world.frame(e, 1300, World::parentAt(0, 0, 0));
  CHECK(world.entities.empty());

  cgs.beFeaturesEnabled = CG_BE_FX;
  REQUIRE(FX_Active(e));
  world.frame(e, 1400, World::parentAt(0, 0, 0));
  CHECK(world.entities.size() == 1);
}

TEST_CASE("fx: fxReload keeps the handle", "[cgame][fx]")
{
  World world("a {\nsize 2\nlight\n}");
  fxHandle_t a = world.script("a");
  fxParent_t origin = World::parentAt(0, 0, 0);

  INFO(joined(world.printed));
  REQUIRE(FX_Active(a));

  world.frame(a, 1000, origin);
  CHECK(world.lights[0].intensity == Catch::Approx(2.0f));

  world.files["scripts/fx_weapons.fx"] = "a {\nsize 9\nlight\n}\nb {\nlight\n}\n";
  FX_Reload();

  CHECK(world.script("a") == a);
  REQUIRE(FX_Active(a));
  world.frame(a, 1100, origin);
  CHECK(world.lights[0].intensity == Catch::Approx(9.0f));
  CHECK(FX_Active(world.script("b")));
}

TEST_CASE("fx: a model", "[cgame][fx]")
{
  World world("m {\nmodel models/weaphits/ring02.md3\nsize 2\ndirModel\n}");
  fxHandle_t m = world.script("m");
  fxParent_t parent = World::parentAt(4, 5, 6);

  INFO(joined(world.printed));
  REQUIRE(FX_Active(m));

  parent.flags |= FXP_DIR;
  VectorSet(parent.dir, 0, 0, -1);

  world.frame(m, 1000, parent);
  REQUIRE(world.entities.size() == 1);
  CHECK(world.entities[0].reType == RT_MODEL);
  CHECK(world.entities[0].hModel == world.handle("models/weaphits/ring02.md3"));
  CHECK(world.entities[0].nonNormalizedAxes == qtrue);
  // the size is the scale: the axes are twice as long
  CHECK(world.entities[0].axis[0][2] == Catch::Approx(-2.0f).margin(1e-4f));
  CHECK(world.entities[0].origin[0] == Catch::Approx(4.0f));
}

TEST_CASE("fx: a trace moves the effect to the wall", "[cgame][fx]")
{
  World world("tr {\ncopy velocity dir\ntrace\nsize 1\nlight\n}");
  fxHandle_t tr = world.script("tr");
  fxParent_t parent = World::parentAt(0, 0, 10);

  INFO(joined(world.printed));
  REQUIRE(FX_Active(tr));

  parent.flags |= FXP_VELOCITY;
  VectorSet(parent.velocity, 0, 0, -1);

  // the world has a floor at zero
  world.traceFraction = 0.5f;
  VectorSet(world.traceEnd, 0, 0, 0);
  world.frame(tr, 1000, parent);
  REQUIRE(world.lights.size() == 1);
  CHECK(world.lights[0].org[2] == Catch::Approx(0.0f).margin(1e-3f));

  // nothing in the way: it stays where it is
  world.traceFraction = 1.0f;
  world.frame(tr, 1100, parent);
  REQUIRE(world.lights.size() == 1);
  CHECK(world.lights[0].org[2] == Catch::Approx(10.0f).margin(1e-3f));
}

TEST_CASE("fx: quotes and comments", "[cgame][fx]")
{
  World world("// effects\nc {\n/* a block\n of comment */emitter \"0.5 + 0.25\" {\nsprite // one\n}\n}\n");
  fxHandle_t c = world.script("c");

  INFO(joined(world.printed));
  REQUIRE(FX_Active(c));

  world.frame(c, 1000, World::parentAt(0, 0, 0));
  CHECK(world.entities.size() == 1);
  // the life in quotes is 0.75 seconds
  world.frame(1600);
  CHECK(world.entities.size() == 1);
  world.frame(1800);
  CHECK(world.entities.empty());
}

TEST_CASE("fx: the death of a particle", "[cgame][fx]")
{
  World world("dd {\nemitter 0.2 {\nsprite\ndeath {\nsize 3\nlight\n}\n}\n}");
  fxHandle_t dd = world.script("dd");

  INFO(joined(world.printed));
  REQUIRE(FX_Active(dd));

  world.frame(dd, 1000, World::parentAt(0, 0, 0));
  CHECK(world.entities.size() == 1);
  CHECK(world.lights.empty());

  world.frame(1300);
  // the particle is over, and what it does at the end is done once
  CHECK(world.entities.empty());
  REQUIRE(world.lights.size() == 1);
  CHECK(world.lights[0].intensity == Catch::Approx(3.0f));
}

TEST_CASE("fx: fxList tells what is there", "[cgame][fx]")
{
  World world("a {\nlight\n}\nbroken {\nnosuchcommand\n}");

  CHECK(world.script("a") != 0);
  world.printed.clear();
  FX_List();

  const std::string printed = joined(world.printed);
  CHECK(printed.find("a  ") != std::string::npos);
  CHECK(printed.find("broken  does not compile") != std::string::npos);
  CHECK(printed.find("1 do not compile") != std::string::npos);
}

TEST_CASE("fx: the hooks hand the scripts what they need", "[cgame][fx]")
{
  World world("weapon/rocket/projectile {\nmodel models/ammo/rocket/rocket.md3\ndirModel\n"
              "loopSound \"sound/fly.wav\"\n}\n"
              "weapon/rocket/flash {\nsize 300\nlight\n}\n"
              "weapon/rocket/impact {\nlight\n}\n"
              "weapon/rail/trail {\nsize 4\nemitter 1 {\ncolorFade 0\nBeam\n}\n}\n"
              "weapon/lightning/trail {\nsize 16\nbeam\n}\n"
              "weapon/grapple/trail {\nsize 10\nbeam\n}\n"
              "weapon/grapple/projectile {\nmodel models/ammo/rocket/rocket.md3\ndirModel\n}\n"
              "weapon/common/bubbles {\nsize 3\nsprite\n}\n"
              "player/teleportIn {\nlight\n}\n"
              "player/gibbed {\nscale velocity velocity 0.01\nlight\n}\n"
              "player/haste {\nlight\n}\n");
  int key = 0;

  INFO(joined(world.printed));
  CHECK(joined(world.printed).find("does not compile") == std::string::npos);

  // a missile: its model, and the sound of its flight for its entity
  world.begin(1000);
  int drawn = FX_Missile(WP_ROCKET_LAUNCHER, vec3_t {1.0f, 2.0f, 3.0f}, vec3_t {0.0f, 0.0f, -100.0f}, 90, 7, &key);
  world.end();
  CHECK(drawn == FX_MISSILE_PROJECTILE);
  REQUIRE(world.entities.size() == 1);
  CHECK(world.entities[0].reType == RT_MODEL);
  CHECK(world.entities[0].hModel == world.handle("models/ammo/rocket/rocket.md3"));
  CHECK(world.entities[0].origin[1] == Catch::Approx(2.0f));
  // the missile looks where it flies: the spin turns it around that line
  CHECK(world.entities[0].axis[0][2] == Catch::Approx(-1.0f).margin(1e-3f));
  REQUIRE(world.loops.size() == 1);
  CHECK(world.loops[0].entityNum == 7);
  CHECK(world.loops[0].handle == world.handle("sound/fly.wav"));

  // a missile the client predicts has no entity: it is silent
  world.begin(1100);
  drawn = FX_Missile(WP_ROCKET_LAUNCHER, vec3_t {1.0f, 2.0f, 3.0f}, vec3_t {0.0f, 0.0f, -100.0f}, 0, -1, &key);
  world.end();
  CHECK(drawn == FX_MISSILE_PROJECTILE);
  CHECK(world.loops.empty());

  // a weapon without scripts, or none at all, is the cgame's own
  CHECK(FX_Missile(WP_GAUNTLET, vec3_origin, vec3_origin, 0, 1, &key) == 0);
  CHECK(FX_Missile(-1, vec3_origin, vec3_origin, 0, 1, &key) == 0);

  // the flash: the light where the tag of the flash is
  refEntity_t flash {};
  VectorSet(flash.origin, 5.0f, 6.0f, 7.0f);
  VectorSet(flash.axis[0], 1.0f, 0.0f, 0.0f);
  VectorSet(flash.axis[1], 0.0f, 1.0f, 0.0f);
  VectorSet(flash.axis[2], 0.0f, 0.0f, 1.0f);
  world.begin(1200);
  CHECK(FX_Flash(WP_ROCKET_LAUNCHER, &flash, 0, &key));
  CHECK_FALSE(FX_Flash(WP_GAUNTLET, &flash, 0, &key));
  world.end();
  REQUIRE(world.lights.size() == 1);
  CHECK(world.lights[0].intensity == Catch::Approx(300.0f));
  CHECK(world.lights[0].org[2] == Catch::Approx(7.0f));

  // the impact: where it landed
  world.begin(1300);
  CHECK(FX_Impact(WP_ROCKET_LAUNCHER, -1, flash.origin, flash.axis[2]));
  CHECK_FALSE(FX_Impact(WP_GAUNTLET, -1, flash.origin, flash.axis[2]));
  world.end();
  REQUIRE(world.lights.size() == 1);
  CHECK(world.lights[0].org[0] == Catch::Approx(5.0f));

  // the rail: the beam in the colors of the one who shot it, from a little lower
  clientInfo_t shooter {};
  VectorSet(shooter.colors.railCore, 1.0f, 0.0f, 0.0f);
  VectorSet(shooter.colors.railRings, 0.0f, 1.0f, 0.0f);
  world.begin(1400);
  CHECK(FX_Rail(&shooter, vec3_t {0.0f, 0.0f, -100.0f}, vec3_t {100.0f, 0.0f, -100.0f}));
  world.end();
  REQUIRE(world.polys() == 1);
  CHECK(world.polyVerts[0].modulate[0] == 255);
  CHECK(world.polyVerts[0].modulate[1] == 0);
  // the beam starts four units below the shot, as the built-in one, and ends where it ended
  CHECK(world.polyVerts[0].xyz[2] == Catch::Approx(-104.0f).margin(1e-2f));
  CHECK(world.polyVerts[1].xyz[2] == Catch::Approx(-104.0f).margin(1e-2f));
  CHECK(world.polyVerts[2].xyz[0] == Catch::Approx(100.0f).margin(1e-2f));
  CHECK(world.polyVerts[2].xyz[2] == Catch::Approx(-100.0f).margin(1e-2f));

  // the beam of the rail lives a second: it is gone before the next one is looked at
  FX_Reset();

  // the lightning: the shaft in the color the lightning was given
  world.begin(1500);
  CHECK(FX_Lightning(vec3_t {0.0f, 0.0f, -100.0f}, vec3_t {0.0f, 300.0f, -100.0f}, vec3_t {0.5f, 0.5f, 1.0f}, &key));
  world.end();
  CHECK(world.polys() == 1);
  CHECK(world.polyVerts[0].modulate[0] == 127);
  CHECK(world.polyVerts[0].modulate[1] == 127);
  CHECK(world.polyVerts[0].modulate[2] == 255);

  // bubbles: in the water at both ends of the shot, and nowhere out of it
  world.begin(1600);
  world.pointContents = CONTENTS_WATER;
  CHECK(FX_Bubbles(vec3_t {0.0f, 0.0f, -10.0f}, vec3_t {50.0f, 0.0f, -10.0f}, &key));
  world.pointContents = 0;
  CHECK(FX_Bubbles(vec3_t {0.0f, 0.0f, 10.0f}, vec3_t {50.0f, 0.0f, 10.0f}, &key));
  world.end();
  CHECK(world.entities.size() == 2);

  // teleport in, low as the built-in effect: teleport out is not there
  world.begin(1700);
  CHECK(FX_Teleport(qtrue, vec3_t {4.0f, 4.0f, 24.0f}));
  CHECK_FALSE(FX_Teleport(qfalse, vec3_t {4.0f, 4.0f, 24.0f}));
  world.end();
  REQUIRE(world.lights.size() == 1);
  CHECK(world.lights[0].org[2] == Catch::Approx(0.0f));

  // gibs: with the velocity of the player, the one its state was pushed with
  world.begin(1800);
  entityState_t body {};

  VectorSet(body.pos.trDelta, 100.0f, 0.0f, 0.0f);
  CHECK(FX_Gibbed(vec3_origin, &body, qfalse, &key));
  world.end();
  REQUIRE(world.lights.size() == 1);
  CHECK(world.lights[0].intensity == Catch::Approx(1.0f));

  // haste: low behind the runner
  world.begin(1900);
  CHECK(FX_Haste(vec3_t {0.0f, 0.0f, 16.0f}, &key));
  world.end();
  REQUIRE(world.lights.size() == 1);
  CHECK(world.lights[0].org[2] == Catch::Approx(0.0f));

  // the grapple: the rope from the hook back to the gun of the one who shot it,
  // and the hook itself
  centity_t hook {};
  centity_t shooterEnt {};
  VectorSet(hook.currentState.pos.trBase, 500.0f, 0.0f, 0.0f);
  hook.currentState.otherEntityNum = 3;
  hook.currentState.time = 700;
  VectorSet(shooterEnt.lerpOrigin, 0.0f, 0.0f, 0.0f);
  cg_entities[3] = shooterEnt;
  world.begin(1950);
  VectorCopy(hook.currentState.pos.trBase, hook.lerpOrigin);
  drawn = FX_Grapple(&hook);
  world.end();
  CHECK(drawn == (FX_MISSILE_TRAIL | FX_MISSILE_PROJECTILE));
  CHECK(world.polys() == 1);
  // the rope starts at the hook and ends 20 up at the shooter
  CHECK(world.polyVerts[0].xyz[0] == Catch::Approx(500.0f).margin(1e-2f));
  CHECK(world.polyVerts[2].xyz[0] == Catch::Approx(0.0f).margin(1e-2f));
  CHECK(world.polyVerts[2].xyz[2] == Catch::Approx(20.0f).margin(1e-2f));
  REQUIRE(world.entities.size() == 1);
  CHECK(world.entities[0].hModel == world.handle("models/ammo/rocket/rocket.md3"));
}

TEST_CASE("fx: makeAngles, inverse, normalize and the stack", "[cgame][fx]")
{
  World world("a {\ndir 0 0 0\n}\n"
              "ok {\nmakeAngles dir v0\nsize v00\nlight\n}");
  fxHandle_t a = world.script("a");
  fxHandle_t ok = world.script("ok");
  fxParent_t origin = World::parentAt(0, 0, 0);

  INFO(joined(world.printed));
  // a vector is not set with a math line: that is not a command
  CHECK(a == 0);
  REQUIRE(FX_Active(ok));

  // the angles of what points straight up: Q3 pitches that with -90
  origin.flags |= FXP_DIR;
  VectorSet(origin.dir, 0.0f, 0.0f, 1.0f);
  world.frame(ok, 1000, origin);
  REQUIRE(world.lights.size() == 1);
  CHECK(world.lights[0].intensity == Catch::Approx(-90.0f).margin(1e-3f));

  // inverse, normalize, and push and pop of a vector
  World more("b {\ninverse dir dir\nsize dir2\nlight\n}\n"
             "c {\nnormalize dir dir\nsize dir2\nlight\n}\n"
             "d {\npush dir\nscale dir dir 0\npop dir\nsize dir2\nlight\n}\n"
             "e {\npush dir\nscale dir dir 0\nlight\nsize dir2\nlight\n}");
  fxHandle_t b = more.script("b");
  fxHandle_t c = more.script("c");
  fxHandle_t d = more.script("d");
  fxHandle_t e = more.script("e");
  fxParent_t up = World::parentAt(0, 0, 0);

  INFO(joined(more.printed));
  REQUIRE(FX_Active(b));
  REQUIRE(FX_Active(c));
  REQUIRE(FX_Active(d));
  REQUIRE(FX_Active(e));
  up.flags |= FXP_DIR;
  VectorSet(up.dir, 0.0f, 0.0f, 3.0f);

  more.frame(b, 1000, up);
  REQUIRE(more.lights.size() == 1);
  CHECK(more.lights[0].intensity == Catch::Approx(-3.0f).margin(1e-4f));

  more.frame(c, 1100, up);
  REQUIRE(more.lights.size() == 1);
  CHECK(more.lights[0].intensity == Catch::Approx(1.0f).margin(1e-4f));

  more.frame(d, 1200, up);
  REQUIRE(more.lights.size() == 1);
  CHECK(more.lights[0].intensity == Catch::Approx(3.0f).margin(1e-4f));

  // without the pop the vector stays as the script left it
  more.frame(e, 1300, up);
  REQUIRE(more.lights.size() == 2);
  CHECK(more.lights[1].intensity == Catch::Approx(0.0f).margin(1e-4f));
}

// a file of the assets of the repository, read from where this test lies
std::string assetFile(const std::string& name)
{
  std::string here = __FILE__;      // <root>/code/tests/test_cg_fx.cxx

  std::replace(here.begin(), here.end(), '\\', '/');
  for (int i = 0; i < 3; i++)
  {
    here = here.substr(0, here.rfind('/'));
  }
  std::ifstream in(here + "/assets/scripts/" + name);
  std::ostringstream text;

  text << in.rdbuf();
  return text.str();
}

TEST_CASE("fx: the scripts that ship with the mod compile", "[cgame][fx]")
{
  const std::string weapons = assetFile("fx_weapons.fx");
  const std::string player = assetFile("fx_player.fx");

  REQUIRE_FALSE(weapons.empty());
  REQUIRE_FALSE(player.empty());

  World world(weapons, player);

  INFO(joined(world.printed));
  const std::string printed = joined(world.printed);

  // every error of the compiler says on which line of which script it is
  CHECK(printed.find(", line ") == std::string::npos);
  CHECK(printed.find("do not compile") == std::string::npos);
  CHECK(printed.find("left out") == std::string::npos);

  // what the hooks ask for by name is there
  const struct
  {
    int weapon;
    qboolean flash;
    qboolean impact;
    qboolean projectile;
    qboolean trail;
  } wanted[] = {
    {WP_GAUNTLET, qtrue, qfalse, qfalse, qfalse},
    {WP_MACHINEGUN, qfalse, qtrue, qfalse, qtrue},
    {WP_SHOTGUN, qtrue, qtrue, qfalse, qtrue},
    {WP_GRENADE_LAUNCHER, qtrue, qtrue, qtrue, qtrue},
    {WP_ROCKET_LAUNCHER, qtrue, qtrue, qtrue, qtrue},
    {WP_PLASMAGUN, qtrue, qtrue, qtrue, qtrue},
    {WP_RAILGUN, qtrue, qtrue, qfalse, qtrue},
    {WP_LIGHTNING, qtrue, qtrue, qfalse, qtrue},
    {WP_BFG, qtrue, qtrue, qtrue, qtrue},
    {WP_GRAPPLING_HOOK, qtrue, qfalse, qtrue, qtrue},
  };
  for (const auto& item : wanted)
  {
    INFO("weapon " << item.weapon);
    CHECK(FX_Active(fxWeapons[item.weapon].flash) == item.flash);
    CHECK(FX_Active(fxWeapons[item.weapon].impact) == item.impact);
    CHECK(FX_Active(fxWeapons[item.weapon].projectile) == item.projectile);
    CHECK(FX_Active(fxWeapons[item.weapon].trail) == item.trail);
    CHECK_FALSE(FX_Active(fxWeapons[item.weapon].fire));
  }
  CHECK(FX_Active(fxCommon.bubbles));
  CHECK(FX_Active(fxCommon.teleportIn));
  CHECK(FX_Active(fxCommon.teleportOut));
  CHECK(FX_Active(fxCommon.gibbed));
  CHECK(FX_Active(fxCommon.haste));
  CHECK(FX_Active(fxCommon.hitBlood));
  CHECK(FX_Active(fxCommon.hitDrops));
  CHECK(FX_Active(fxCommon.railBlood));
  CHECK(FX_Active(world.script("test/wallhack")));
  CHECK(FX_Active(world.script("test/burst")));
}

TEST_CASE("fx: the shipped scripts run a few frames without harm", "[cgame][fx]")
{
  const std::string weapons = assetFile("fx_weapons.fx");

  REQUIRE_FALSE(weapons.empty());
  World world(weapons);

  // the cvars the scripts read: the engine's and the cgame's
  world.cvars["r_railCoreWidth"] = "6";
  world.cvars["r_railWidth"] = "16";
  world.cvars["r_railSegmentLength"] = "32";
  world.cvars["cg_railTrailTime"] = "400";
  world.cvars["cg_oldrail"] = "1";

  INFO(joined(world.printed));
  REQUIRE(FX_Active(fxWeapons[WP_ROCKET_LAUNCHER].trail));

  fxParent_t origin = World::parentAt(0, 0, 0);
  int key = 0;

  // a rocket on its way, its trail behind it, and where it ends
  for (int step = 0; step < 20; step++)
  {
    origin.origin[0] = 100.0f + 40.0f * step;
    world.begin(1000 + 50 * step);
    FX_Missile(WP_ROCKET_LAUNCHER, origin.origin, vec3_t {800.0f, 0.0f, 0.0f}, step * 12, 5, &key);
    world.end();
  }
  CHECK(fx.last.entityCount > 0);

  world.begin(2000);
  FX_Impact(WP_ROCKET_LAUNCHER, -1, origin.origin, vec3_t {0.0f, 0.0f, 1.0f});
  world.end();
  CHECK(world.lights.size() == 1);
  CHECK(world.marks == 1);
  CHECK(world.sounds.size() == 1);

  // a rail through the air, and the burst from the console
  world.begin(2100);
  clientInfo_t shooter {};
  VectorSet(shooter.colors.railCore, 1.0f, 1.0f, 1.0f);
  VectorSet(shooter.colors.railRings, 1.0f, 1.0f, 0.0f);
  CHECK(FX_Rail(&shooter, vec3_t {0.0f, 0.0f, 40.0f}, vec3_t {1000.0f, 0.0f, 40.0f}));
  world.end();
  CHECK(world.polys() > 0);

  for (int time = 2200; time < 4000; time += 100)
  {
    world.begin(time);
    FX_Fire("test/burst");
    world.end();
  }
  CHECK(fx.last.entityCount > 0);

  // and not one warning through all of it
  CHECK(fx.warned == 0);
}

// What a script has around an emitter when a particle is born is what the
// body of the emitter starts from, every frame of the particle's life. The
// first variable the body reads is rarely the first of them all, and what it
// reads is not always next to the rest of it.
TEST_CASE("fx: what an emitter hands to its particles", "[cgame][fx]")
{
  // the body reads t3, far from the color, the turn and the shader; what it
  // makes of t3 is for that frame only
  World world("t {\n"
              "shader puff\n"
              "color 1 0 0\n"
              "rotate 90\n"
              "t3 7\n"
              "emitter 2 {\n"
              "size t3\n"
              "t3 t3 * 2\n"
              "sprite\n"
              "}\n"
              "}");
  fxHandle_t t = world.script("t");
  fxParent_t parent = World::parentAt(100, 0, 0);
  const int puff = world.handle("puff");

  INFO(joined(world.printed));
  REQUIRE(FX_Active(t));

  world.frame(t, 1000, parent);

  INFO(joined(world.printed));
  REQUIRE(world.entities.size() == 1);
  CHECK(world.entities[0].reType == RT_SPRITE);
  CHECK(world.entities[0].customShader == puff);
  CHECK(world.entities[0].radius == Catch::Approx(7.0f));
  CHECK(world.entities[0].rotation == Catch::Approx(90.0f));
  CHECK(world.entities[0].shaderRGBA[0] == 255);
  CHECK(world.entities[0].shaderRGBA[1] == 0);
  CHECK(world.entities[0].shaderRGBA[2] == 0);
  CHECK(world.entities[0].shaderRGBA[3] == 255);

  // the frames after begin with what the particle was given, not with what it made
  for (int time = 1100; time <= 1200; time += 100)
  {
    INFO("time " << time);
    world.frame(time);

    REQUIRE(world.entities.size() == 1);
    CHECK(world.entities[0].customShader == puff);
    CHECK(world.entities[0].radius == Catch::Approx(7.0f));
    CHECK(world.entities[0].rotation == Catch::Approx(90.0f));
    CHECK(world.entities[0].shaderRGBA[1] == 0);
  }
}

// The smoke of a rocket is a sprite of smokePuff, white, turned as the script
// says, and as wide as the script says: not a gray box of the default image.
TEST_CASE("fx: the smoke of a rocket is smoke", "[cgame][fx]")
{
  const std::string weapons = assetFile("fx_weapons.fx");

  REQUIRE_FALSE(weapons.empty());
  World world(weapons);
  int key = 0;
  int sprites = 0;

  INFO(joined(world.printed));
  REQUIRE(FX_Active(fxWeapons[WP_ROCKET_LAUNCHER].trail));

  // a rocket and a grenade on their way, each leaving its smoke behind
  for (int step = 0; step < 20; step++)
  {
    vec3_t origin {100.0f + 40.0f * step, 0.0f, 0.0f};
    vec3_t velocity {800.0f, 0.0f, 0.0f};

    world.begin(1000 + 50 * step);
    FX_Missile(WP_ROCKET_LAUNCHER, origin, velocity, step * 12, 5, &key);
    origin[1] = 500.0f;
    FX_Missile(WP_GRENADE_LAUNCHER, origin, velocity, step * 12, 6, &key);
    world.end();
  }

  const int smoke = world.handle("smokePuff");

  for (int time = 2000; time < 3600; time += 50)
  {
    world.begin(time);
    world.end();
    for (const refEntity_t& ent : world.entities)
    {
      INFO("time " << time << ", sprite " << sprites);
      CHECK(ent.reType == RT_SPRITE);
      CHECK(ent.customShader == smoke);
      CHECK(ent.radius > 0.0f);
      CHECK(ent.radius <= 48.0f);
      CHECK(ent.rotation >= 0.0f);
      CHECK(ent.rotation < 360.0f);
      CHECK(ent.shaderRGBA[0] == 255);
      CHECK(ent.shaderRGBA[1] == 255);
      CHECK(ent.shaderRGBA[2] == 255);
      CHECK(ent.shaderRGBA[3] <= 84);
      sprites++;
    }
  }
  CHECK(sprites > 0);
}

// Each powerup of the parent is a word of its own: one is not read as another
TEST_CASE("fx: the powerups of the parent are told apart", "[cgame][fx]")
{
  World world("q {\nif parentquad {\nsize 1\n} else {\nsize 0\n}\nlight\n}\n"
              "h {\nif parenthaste {\nsize 10\n} else {\nsize 0\n}\nlight\n}\n"
              "f {\nif parentflight {\nsize 100\n} else {\nsize 0\n}\nlight\n}");
  fxHandle_t q = world.script("q");
  fxHandle_t h = world.script("h");
  fxHandle_t f = world.script("f");
  fxParent_t parent = World::parentAt(0, 0, 0);

  INFO(joined(world.printed));
  REQUIRE(FX_Active(q));
  REQUIRE(FX_Active(h));
  REQUIRE(FX_Active(f));

  // what a shot of one with quad and flight carries
  parent.flags |= FXP_POWERUPS;
  parent.powerups = (1 << PW_QUAD) | (1 << PW_FLIGHT);

  world.frame(q, 1000, parent);
  REQUIRE(world.lights.size() == 1);
  CHECK(world.lights[0].intensity == Catch::Approx(1.0f));

  world.frame(h, 1100, parent);
  REQUIRE(world.lights.size() == 1);
  CHECK(world.lights[0].intensity == Catch::Approx(0.0f));

  world.frame(f, 1200, parent);
  REQUIRE(world.lights.size() == 1);
  CHECK(world.lights[0].intensity == Catch::Approx(100.0f));

  // told nothing: no powerup is on
  parent.flags &= ~FXP_POWERUPS;
  parent.powerups = 0;
  world.frame(f, 1300, parent);
  REQUIRE(world.lights.size() == 1);
  CHECK(world.lights[0].intensity == Catch::Approx(0.0f));
}

// Every command is read as long as it was written. A command that reads one
// word too few has the interpreter take a word of its own operand for what
// comes after it: so every command stands in front of the same two, a size
// and a light, and the light has to be there with that size.
TEST_CASE("fx: every command is read to its end", "[cgame][fx]")
{
  static const struct
  {
    const char* name;
    const char* body;
  } commands[] = {
    {"emitter", "emitter 1 {\nsprite\n}"},
    {"repeat", "repeat 3 {\nsize 1\n}"},
    {"once", "once {\nsize 1\n}"},
    {"interval", "interval 5 {\nsize 1\n}"},
    {"distance", "distance 5 {\nsize 1\n}"},
    {"if, elif, else", "if 0 {\nsize 1\n} elif 0 {\nsize 2\n} else {\nsize 3\n}"},
    {"if, else", "if 1 {\nsize 1\n} else {\nsize 2\n}"},
    {"sprite", "sprite"},
    {"beam", "beam"},
    {"quad", "quad"},
    {"rings", "rings"},
    {"spark", "spark"},
    {"decal", "decal alpha energy temp 3"},
    {"trace", "trace"},
    {"script", "script helper"},
    {"color", "color 1 0 0"},
    {"colorList", "colorList 0 {\n1 0 0\n0 1 0\n}"},
    {"colorBlend", "colorBlend 0.5 {\n1 0 0\n0 1 0\n}"},
    {"colorHue", "colorHue 0.5"},
    {"colorScale", "colorScale 2"},
    {"red", "red 0.5"},
    {"green", "green 0.5"},
    {"blue", "blue 0.5"},
    {"alpha", "alpha 0.5"},
    {"colorFade", "colorFade 0.5"},
    {"alphaFade", "alphaFade 0.5"},
    {"shaderClear", "shaderClear"},
    {"shader", "shader puff"},
    {"shaderList", "shaderList 1 {\npuff\nflare\n}"},
    {"model", "model models/gibs/leg.md3"},
    {"modelList", "modelList 0 {\nmodels/gibs/arm.md3\nmodels/gibs/leg.md3\n}"},
    {"dirModel", "dirModel"},
    {"anglesModel", "anglesModel"},
    {"axisModel", "axisModel"},
    {"sound", "sound sound/weapons/rocket/rocklx1a.wav"},
    {"soundList", "soundList {\nsound/weapons/rocket/rocklx1a.wav\nsound/weapons/grenade/grenb1a.wav\n}"},
    {"loopSound", "loopSound sound/weapons/rocket/rockfly.wav"},
    {"vibrate", "vibrate 5"},
    {"push", "push origin"},
    {"pop", "push origin\npop v0"},
    {"push of a color", "push color"},
    {"pushParent", "pushParent size"},
    {"scale", "scale dir v0 2"},
    {"copy", "copy dir v0"},
    {"add", "add dir v0 v1"},
    {"addScale", "addScale dir v0 v1 2"},
    {"sub", "sub dir v0 v1"},
    {"subScale", "subScale dir v0 v1 2"},
    {"rotateAround", "rotateAround v1 dir v0 45"},
    {"inverse", "inverse v0"},
    {"normalize", "normalize v0"},
    {"perpendicular", "perpendicular dir v1"},
    {"random", "random v0"},
    {"clear", "clear v0"},
    {"wobble", "wobble dir v0 10"},
    {"makeAngles", "makeAngles dir angles"},
    {"a number of the run", "t0 3"},
    {"math of a number", "t0 3 * 2 + rand"},
  };

  for (const auto& command : commands)
  {
    INFO(command.name);

    // what every one of them may need: something to draw with, and to draw
    World world(std::string("helper {\nsize 1\n}\n"
                            "c {\nshader puff\nsize 5\nwidth 2\nmodel models/gibs/arm.md3\n")
                + command.body + "\nsize 7\nlight\n}");
    fxHandle_t c = world.script("c");
    fxParent_t parent {};
    const int warned = fx.warned;

    INFO(joined(world.printed));
    REQUIRE(FX_Active(c));

    parent.flags = FXP_ORIGIN | FXP_VELOCITY | FXP_DIR | FXP_ENTITYNUM;
    VectorSet(parent.origin, 10.0f, 20.0f, 30.0f);
    VectorSet(parent.velocity, 0.0f, 0.0f, -100.0f);
    VectorSet(parent.dir, 0.0f, 0.0f, -1.0f);
    parent.entityNum = 5;

    world.frame(c, 1000, parent);
    CHECK(fx.warned == warned);
    CHECK(fx.runDepth == 0);
    REQUIRE(world.lights.size() == 1);
    CHECK(world.lights[0].intensity == Catch::Approx(7.0f));
  }
}

// The impact and the death block of an emitter are skipped on the way through
// its body, and are run when the particle hits, and when its life is over. A
// skip that lands a word off has the rest of the body read as commands: so
// this particle draws before both, and goes on drawing after.
TEST_CASE("fx: the impact and the death blocks of a particle", "[cgame][fx]")
{
  // it falls on the floor: a red light every time it hits fast, a green one where it ends
  World world("t {\n"
              "shader puff\n"
              "color 1 1 1\n"
              "size 3\n"
              "emitter 0.6 {\n"
              "moveBounce 800 0.4\n"
              "sprite\n"
              "impact 100 {\n"
              "size 30\n"
              "color 1 0 0\n"
              "light\n"
              "}\n"
              "death {\n"
              "size 40\n"
              "color 0 1 0\n"
              "light\n"
              "}\n"
              "}\n}");
  fxHandle_t t = world.script("t");
  fxParent_t parent = World::parentAt(0, 0, 50);
  int key = 0;
  int hits = 0;
  int ends = 0;

  INFO(joined(world.printed));
  REQUIRE(FX_Active(t));

  parent.flags |= FXP_VELOCITY;
  VectorSet(parent.velocity, 0.0f, 0.0f, -300.0f);
  world.floorZ = 0.0f;
  world.begin(1000);
  FX_Run(t, &parent, &key);
  world.end();

  // born: drawn once, and it has hit nothing yet
  REQUIRE(world.entities.size() == 1);
  CHECK(world.lights.empty());

  for (int time = 1050; time <= 1650; time += 50)
  {
    world.begin(time);
    world.end();

    INFO("time " << time);
    for (const World::Light& light : world.lights)
    {
      if (light.r > 0.9f && light.g == 0.0f)
      {
        // where it hit, at the width of its impact block: and still drawn
        hits++;
        CHECK(light.intensity == Catch::Approx(30.0f));
        CHECK(light.org[2] == Catch::Approx(0.0f).margin(0.5f));
        CHECK(world.entities.size() == 1);
      }
      else if (light.g > 0.9f && light.r == 0.0f)
      {
        ends++;
        CHECK(light.intensity == Catch::Approx(40.0f));
      }
      else
      {
        FAIL("a light that is of neither block");
      }
    }
  }

  // fast on the floor twice: the first bounce is fast enough, the one after is not
  CHECK(hits == 2);
  CHECK(ends == 1);

  // over, and gone
  world.frame(1700);
  CHECK(world.entities.empty());
  CHECK(fx.entityLive == 0);
  CHECK(fx.warned == 0);
}

// ===== the scripts the mod ships with, for the pieces of a body and its blood =====

// a body standing at (0, 0, 40), looking along x, pushed by the server at speed
entityState_t standing(const vec3_t speed)
{
  entityState_t body {};

  body.number = 5;
  body.eType = ET_PLAYER;
  body.legsAnim = LEGS_IDLE;
  VectorCopy(speed, body.pos.trDelta);
  return body;
}

// a rocket that flew along x tore the body: its hit is in the snapshot
void rocketHit(World& world)
{
  entityState_t& rocket = world.snapshot.entities[world.snapshot.numEntities++];

  rocket.eType = ET_GENERAL;
  rocket.event = EV_MISSILE_HIT;
  rocket.weapon = WP_ROCKET_LAUNCHER;
  rocket.otherEntityNum = 5;
  rocket.pos.trType = TR_LINEAR;
  VectorSet(rocket.pos.trDelta, 200.0f, 0.0f, 0.0f);
}

int countModels(const World& world)
{
  int count = 0;

  for (const refEntity_t& ent : world.entities)
  {
    count += (ent.reType == RT_MODEL) ? 1 : 0;
  }
  return count;
}

// the sprites of the frame drawn with that shader; with every shader when it is -1
int countSprites(const World& world, int shader)
{
  int count = 0;

  for (const refEntity_t& ent : world.entities)
  {
    if (ent.reType == RT_SPRITE && (shader < 0 || ent.customShader == shader))
    {
      count++;
    }
  }
  return count;
}

int bloodSprites(const World& world, const int trails[2])
{
  return countSprites(world, trails[0]) + countSprites(world, trails[1]);
}

// the mean of what the pieces of a body go at, and how many there are
void meanOfPieces(vec3_t mean, int& pieces)
{
  VectorClear(mean);
  pieces = 0;
  for (fxEntity_t* entity = fx.entityActive; entity; entity = entity->next)
  {
    if (entity->emitter->flags & FX_EMIT_GIB)
    {
      VectorAdd(mean, entity->velocity, mean);
      pieces++;
    }
  }
  if (pieces)
  {
    VectorScale(mean, 1.0f / pieces, mean);
  }
}

// the sounds of the frame made with one of the three splats of a piece
int splats(World& world)
{
  const char* names[] = {"sound/player/gibimp1.wav", "sound/player/gibimp2.wav", "sound/player/gibimp3.wav"};
  int count = 0;

  for (const World::Sound& sound : world.sounds)
  {
    for (const char* name : names)
    {
      count += (sound.handle == world.handle(name)) ? 1 : 0;
    }
  }
  return count;
}

// The pieces the mod ships with for cg_newGibs 1 (player/gibbedTumble): nine,
// the stock ones, each off the place it has in the body, thrown with the speed
// of the body and a burst around it, and with a blast each by its own speed.
// They turn in flight, bleed until the first bounce, stain where they land,
// splat once, and lie still until they go. Not a flood, and not one word is
// said about it.
TEST_CASE("fx: the shipped gibbing makes the nine tumbling pieces of the cgame", "[cgame][fx]")
{
  const std::string player = assetFile("fx_player.fx");
  const vec3_t origin = {0.0f, 0.0f, 40.0f};
  const vec3_t pushed = {100.0f, 0.0f, 50.0f};
  int key = 0;
  int time;

  REQUIRE_FALSE(player.empty());
  World world("", player);
  const int stock[] = {
    world.handle("models/gibs/abdomen.md3"), world.handle("models/gibs/arm.md3"),
    world.handle("models/gibs/chest.md3"), world.handle("models/gibs/fist.md3"),
    world.handle("models/gibs/foot.md3"), world.handle("models/gibs/forearm.md3"),
    world.handle("models/gibs/intestine.md3"), world.handle("models/gibs/leg.md3"),
  };
  const int head[2] = {world.handle("models/gibs/skull.md3"), world.handle("models/gibs/brain.md3")};
  const int trails[2] = {world.handle("beBloodTrail"), world.handle("beBloodTrail2")};

  world.cvars["cg_newGibs"] = "1";
  world.floorZ = 0.0f;

  INFO(joined(world.printed));
  REQUIRE(FX_Active(fxCommon.gibbed));

  // the body, pushed along x and up: nine pieces off the places they have in it
  const entityState_t body = standing(pushed);

  world.begin(1000);
  CHECK(FX_Gibbed(origin, &body, qfalse, &key));
  world.end();
  REQUIRE(countModels(world) == 9);

  std::vector<int> seen;
  int heads = 0;

  for (const refEntity_t& ent : world.entities)
  {
    if (ent.reType != RT_MODEL)
    {
      continue;
    }
    // inside the box of the standing body: 30 wide, from 24 below its origin up
    INFO("piece at " << ent.origin[0] << ", " << ent.origin[1] << ", " << ent.origin[2]);
    CHECK(std::fabs(ent.origin[0]) <= 15.5f);
    CHECK(std::fabs(ent.origin[1]) <= 15.5f);
    CHECK(ent.origin[2] > 15.0f);
    CHECK(ent.origin[2] < 70.0f);
    seen.push_back(ent.hModel);
    heads += (ent.hModel == head[0] || ent.hModel == head[1]) ? 1 : 0;
  }
  for (int model : stock)
  {
    CHECK(std::count(seen.begin(), seen.end(), model) == 1);
  }
  CHECK(heads == 1);

  // with the speed of the body, and a burst the same on every axis. Without a
  // blast the pieces hop up, as the stock ones. Every one turns, and is a piece
  // a blast throws by its size
  vec3_t mean {};
  int pieces = 0;

  meanOfPieces(mean, pieces);
  CHECK(pieces == 9);
  CHECK(mean[0] == Catch::Approx(100.0f).margin(130.0f));
  CHECK(mean[1] == Catch::Approx(0.0f).margin(130.0f));
  CHECK(mean[2] == Catch::Approx(300.0f).margin(130.0f));
  for (fxEntity_t* piece = fx.entityActive; piece; piece = piece->next)
  {
    if (!(piece->emitter->flags & FX_EMIT_GIB))
    {
      continue;
    }
    INFO("piece");
    CHECK(piece->gibSpeed > 0.9f);
    CHECK(piece->gibSpeed < 1.5f);
    CHECK(VectorLength(piece->turn) > 0.0f);
  }

  // they fly, bounce and lie still; blood behind them until the first bounce
  int mostLive = 0;
  int mostSprites = 0;
  int bled = 0;
  int stains = 0;
  int splatted = 0;

  for (time = 1050; time <= 9000; time += 50)
  {
    world.frame(time);

    const int models = countModels(world);
    const int sprites = countSprites(world, -1);

    INFO("time " << time);
    mostLive = (fx.entityLive > mostLive) ? fx.entityLive : mostLive;
    mostSprites = (sprites > mostSprites) ? sprites : mostSprites;
    stains += world.marks;
    splatted += splats(world);
    if (time < 4500)
    {
      // in the air and in its bounces: the nine pieces are all there, and
      // every sprite is blood, one of the two shaders of the mod
      CHECK(models == 9);
      CHECK(sprites == bloodSprites(world, trails));
      bled += sprites;
    }
    else
    {
      // lying still, until they go one by one: nothing comes from them any more
      CHECK(sprites == 0);
      CHECK(fx.entityLive == models);
      CHECK(world.marks == 0);
    }
  }
  CHECK(bled > 0);
  // every piece stained where it first landed, and some splatted
  CHECK(stains >= 9);
  CHECK(splatted >= 1);
  CHECK(mostLive < 250);
  CHECK(mostSprites < 250);

  // seconds after, the pieces are gone too
  world.frame(9100);
  CHECK(fx.entityLive == 0);

  // torn apart by a rocket that flew along x: the blast throws every piece by
  // its size, 500 u/s along x, and the pieces do not hop: they scatter around
  // the blast, with the speed the body had before the hit
  FX_Reset();
  rocketHit(world);
  world.begin(20000);
  CHECK(FX_Gibbed(origin, &body, qfalse, &key));
  world.end();
  meanOfPieces(mean, pieces);
  CHECK(pieces == 9);
  CHECK(mean[0] == Catch::Approx(100.0f + 500.0f * 1.1533f).margin(130.0f));
  CHECK(mean[1] == Catch::Approx(0.0f).margin(130.0f));
  CHECK(mean[2] == Catch::Approx(50.0f).margin(130.0f));
  CHECK(fx.warned == 0);
}

// The pieces the mod ships with for cg_newGibs 0 (player/gibbedClassic): the
// stock burst. Nine pieces off the middle of the body, whatever pushed it: up
// and aside. They do not turn, stain where they first land, and are no pieces
// for a blast to throw.
TEST_CASE("fx: the shipped gibbing makes the stock burst with the stock pieces", "[cgame][fx]")
{
  const std::string player = assetFile("fx_player.fx");
  const vec3_t origin = {0.0f, 0.0f, 40.0f};
  int key = 0;
  int time;

  REQUIRE_FALSE(player.empty());
  World world("", player);
  const int trails[2] = {world.handle("beBloodTrail"), world.handle("beBloodTrail2")};

  world.cvars["cg_newGibs"] = "0";
  world.floorZ = 0.0f;

  INFO(joined(world.printed));
  REQUIRE(FX_Active(fxCommon.gibbed));

  const entityState_t body = standing(vec3_t {100.0f, 0.0f, 50.0f});

  world.begin(1000);
  CHECK(FX_Gibbed(origin, &body, qfalse, &key));
  world.end();
  REQUIRE(countModels(world) == 9);

  // all off one point, the middle of the body. Up by 250 and aside by up to 250:
  // the push of the server is not in them. They do not turn, and no blast throws them
  vec3_t mean {};
  int pieces = 0;

  meanOfPieces(mean, pieces);
  CHECK(pieces == 0);
  for (fxEntity_t* piece = fx.entityActive; piece; piece = piece->next)
  {
    if (!(piece->emitter->flags & FX_EMIT_TRACE))
    {
      continue;
    }
    INFO("piece");
    CHECK(piece->origin[0] == Catch::Approx(0.0f));
    CHECK(piece->origin[1] == Catch::Approx(0.0f));
    CHECK(piece->origin[2] == Catch::Approx(40.0f));
    CHECK(piece->velocity[2] > 0.0f);
    CHECK(piece->velocity[2] < 500.0f);
    CHECK(std::fabs(piece->velocity[0]) <= 250.0f);
    CHECK(std::fabs(piece->velocity[1]) <= 250.0f);
    CHECK(VectorLength(piece->turn) == 0.0f);
    CHECK(piece->gibSpeed == 0.0f);
    VectorAdd(mean, piece->velocity, mean);
    pieces++;
  }
  CHECK(pieces == 9);
  VectorScale(mean, 1.0f / pieces, mean);
  CHECK(mean[0] == Catch::Approx(0.0f).margin(130.0f));
  CHECK(mean[1] == Catch::Approx(0.0f).margin(130.0f));
  CHECK(mean[2] == Catch::Approx(250.0f).margin(130.0f));

  // they fly, the longest for 1.25 s, and lie still: the stock trail of puffs,
  // each living two seconds, and one stock stain where each of them first
  // lands, none after
  int stains = 0;
  int bled = 0;

  for (time = 1050; time <= 5000; time += 50)
  {
    world.frame(time);
    stains += world.marks;
    if (time < 4500)
    {
      bled += bloodSprites(world, trails);
    }
    else
    {
      CHECK(countSprites(world, -1) == 0);
      CHECK(world.marks == 0);
    }
  }
  CHECK(bled > 0);
  CHECK(stains == 9);
  CHECK(fx.warned == 0);
}

// A frozen body (player/gibbedFrozen), whatever cg_newGibs is: the same nine
// pieces as ice. No blood: no stain, no splat, no red sprite. Steam rises from
// them while they lie.
// A frozen body (player/gibbedFrozen), whatever cg_newGibs is: the same nine
// pieces as ice, drawn as the frozen body itself is drawn: with the shader
// the player asks for (cg_freezeShader) and in the color the cgame resolved
// for that player out of cg_teamFrozenColor or cg_enemyFrozenColor. No blood:
// no stain, no splat, no red sprite. Steam rises from the pieces themselves
// while they lie, and from nowhere else.
TEST_CASE("fx: the shipped gibbing makes ice as the frozen body is drawn, and steam from the pieces", "[cgame][fx]")
{
  const std::string player = assetFile("fx_player.fx");
  const vec3_t origin = {0.0f, 0.0f, 40.0f};
  const char* shaders[] = {"textures/effects/frozen", "textures/effects/frozenNew", "textures/effects/frozenNew2"};
  int key = 0;
  int time = 1000;

  REQUIRE_FALSE(player.empty());
  World world("", player);
  const int steam = world.handle("smokePuff");
  vec3_t savedFrozen {};

  world.floorZ = 0.0f;
  // the color the cgame resolved for the player 5 as one frozen: of his team
  // or of enemies, as the settings say
  VectorCopy(cgs.clientinfo[5].colors.frozen, savedFrozen);
  VectorSet(cgs.clientinfo[5].colors.frozen, 0.25f, 0.5f, 1.0f);

  INFO(joined(world.printed));
  REQUIRE(FX_Active(fxCommon.gibbed));

  for (const char* gibs : {"0", "1", "2"})
  {
    for (int shader = 1; shader <= 3; shader++)
    {
      entityState_t body = standing(vec3_t {100.0f, 0.0f, 50.0f});
      int stains = 0;
      int sounds = 0;
      int steaming = 0;
      int astray = 0;

      body.clientNum = 5;
      world.cvars["cg_newGibs"] = gibs;
      world.cvars["cg_freezeShader"] = std::to_string(shader);
      FX_Reset();
      world.begin(time);
      INFO("cg_newGibs " << gibs << ", cg_freezeShader " << shader);
      CHECK(FX_Gibbed(origin, &body, qtrue, &key));
      world.end();
      REQUIRE(countModels(world) == 9);
      for (const refEntity_t& ent : world.entities)
      {
        if (ent.reType != RT_MODEL)
        {
          continue;
        }
        // the shader asked for, in the color of the frozen body
        CHECK(ent.customShader == world.handle(shaders[shader - 1]));
        CHECK(ent.shaderRGBA[0] == 63);
        CHECK(ent.shaderRGBA[1] == 127);
        CHECK(ent.shaderRGBA[2] == 255);
        CHECK(ent.shaderRGBA[3] == 255);
      }

      for (int step = 50; step <= 5000; step += 50)
      {
        world.frame(time + step);
        stains += world.marks;
        sounds += static_cast<int>(world.sounds.size());
        // the only sprites there are, are steam
        CHECK(countSprites(world, -1) == countSprites(world, steam));
        if (step > 4500)
        {
          // the pieces lie still by now: every puff stands right over one of them
          steaming += countSprites(world, steam);
          for (const refEntity_t& puff : world.entities)
          {
            float nearest = 1e9f;

            if (puff.reType != RT_SPRITE)
            {
              continue;
            }
            for (const refEntity_t& piece : world.entities)
            {
              if (piece.reType == RT_MODEL)
              {
                nearest = std::min(nearest, (float)std::hypot(puff.origin[0] - piece.origin[0],
                                                             puff.origin[1] - piece.origin[1]));
              }
            }
            astray += (nearest > 16.0f) ? 1 : 0;
          }
        }
      }
      CHECK(stains == 0);
      CHECK(sounds == 0);
      CHECK(steaming > 0);
      CHECK(astray == 0);
      time += 6000;
    }
  }
  VectorCopy(savedFrozen, cgs.clientinfo[5].colors.frozen);
  CHECK(fx.warned == 0);
}

// ElectroGib (player/electroGib), for cg_newGibs 2: a flash, fifteen glowing
// spheres that burn the ground where they first land and clack, a spray of
// sparks from where the body was, and a spark behind every sphere while it
// flies. All of it over in a second, as the built-in one.
TEST_CASE("fx: the shipped gibbing makes the ElectroGib", "[cgame][fx]")
{
  const std::string player = assetFile("fx_player.fx");
  const vec3_t origin = {0.0f, 0.0f, 40.0f};
  int key = 0;

  REQUIRE_FALSE(player.empty());
  World world("", player);
  const int sphere = world.handle("models/gibs/sphere.md3");
  const int flash = world.handle("osp2/electroFlash");
  const int spark = world.handle("osp2/electroTracer");

  world.cvars["cg_newGibs"] = "2";
  world.floorZ = 0.0f;
  rocketHit(world);

  INFO(joined(world.printed));
  REQUIRE(FX_Active(fxCommon.gibbed));

  // torn apart by a rocket that flew along x
  const entityState_t body = standing(vec3_t {100.0f, 0.0f, 50.0f});

  world.begin(1000);
  CHECK(FX_Gibbed(origin, &body, qfalse, &key));
  world.end();

  // the flash, the fifteen spheres, and the spray of fifteen sparks. Behind
  // every sphere its first spark already: thirty
  REQUIRE(countModels(world) == 15);
  for (const refEntity_t& ent : world.entities)
  {
    if (ent.reType == RT_MODEL)
    {
      CHECK(ent.hModel == sphere);
    }
  }
  CHECK(countSprites(world, flash) == 1);
  CHECK(countSprites(world, spark) == 30);

  // up and along the blast they go, every one up: 308 on average, by the blast
  vec3_t mean {};
  int going = 0;

  for (fxEntity_t* piece = fx.entityActive; piece; piece = piece->next)
  {
    if (piece->emitter->flags & FX_EMIT_MOVE)
    {
      CHECK(piece->velocity[2] > 100.0f);
      VectorAdd(mean, piece->velocity, mean);
      going++;
    }
  }
  REQUIRE(going == 15);
  VectorScale(mean, 1.0f / going, mean);
  // along the blast, lifted: 0.6 up on 1 along, which is 0.514 up on 0.857
  // along, at 600 u/s give or take a quarter
  CHECK(mean[2] == Catch::Approx(308.0f).margin(50.0f));
  CHECK(mean[0] == Catch::Approx(mean[2] * 1.6667f).margin(80.0f));

  // they come down, burn the ground where each first lands, and are gone with
  // the flash and the sparks, all in a second. The fastest of them, thrown
  // highest, are over before they land: as the built-in ones
  int stains = 0;
  int clacks = 0;
  int mostSprites = 0;

  for (int time = 1050; time <= 2500; time += 50)
  {
    world.frame(time);
    stains += world.marks;
    clacks += static_cast<int>(world.sounds.size());
    mostSprites = std::max(mostSprites, countSprites(world, -1));
  }
  CHECK(stains >= 5);
  CHECK(stains <= 15);
  CHECK(clacks >= 1);
  CHECK(mostSprites > 30);
  CHECK(mostSprites < 400);
  CHECK(fx.entityLive == 0);
  CHECK(fx.warned == 0);
}

// What drips out of the wound of a hit (player/hitDrops): drops, one after another
// from the wound, every one of them leaving a stain where it lands. Machinegun,
// shotgun and lightning two, plasma three, rocket, grenade and BFG six, the
// rest none. Only with the tumbling pieces, as the built-in one.
TEST_CASE("fx: the shipped hit drops drip from the wound by the weapon", "[cgame][fx]")
{
  const std::string player = assetFile("fx_player.fx");
  const vec3_t wound = {0.0f, 0.0f, 50.0f};
  int time = 1000;

  REQUIRE_FALSE(player.empty());
  World world("", player);
  const int trails[2] = {world.handle("beBloodTrail"), world.handle("beBloodTrail2")};

  world.cvars["cg_newGibs"] = "1";
  world.floorZ = 0.0f;

  INFO(joined(world.printed));
  REQUIRE(FX_Active(fxCommon.hitDrops));

  const struct
  {
    int weapon;
    int drops;
  } hits[] = {
    {WP_MACHINEGUN, 2}, {WP_SHOTGUN, 2}, {WP_LIGHTNING, 2},
    {WP_PLASMAGUN, 3},
    {WP_ROCKET_LAUNCHER, 6}, {WP_GRENADE_LAUNCHER, 6}, {WP_BFG, 6},
    {WP_RAILGUN, 0}, {WP_GAUNTLET, 0}, {WP_GRAPPLING_HOOK, 0},
  };
  for (const auto& hit : hits)
  {
    int stains = 0;

    INFO("weapon " << hit.weapon);
    FX_Reset();
    world.begin(time);
    FX_HitDrops(wound, hit.weapon);
    world.end();
    CHECK(fx.entityLive == hit.drops);

    // about the wound, and one every 45 ms
    int drops = 0;

    for (fxEntity_t* drop = fx.entityActive; drop; drop = drop->next)
    {
      drops++;
      CHECK(drop->origin[2] == Catch::Approx(50.0f).margin(1.6f));
      CHECK(drop->startTime >= time);
      CHECK(drop->startTime <= time + 45 * (hit.drops - 1));
    }
    CHECK(drops == hit.drops);

    // they fall, drops of blood of 1.6 to 2.2 units, and every one of them
    // ends on the floor with its stain
    for (int step = 50; step <= 1500; step += 50)
    {
      world.frame(time + step);
      stains += world.marks;
      for (const refEntity_t& ent : world.entities)
      {
        INFO("step " << step);
        CHECK(ent.reType == RT_SPRITE);
        CHECK(((ent.customShader == trails[0]) || (ent.customShader == trails[1])));
        CHECK(ent.radius >= 1.6f);
        CHECK(ent.radius <= 2.2f);
      }
    }
    CHECK(stains == hit.drops);
    CHECK(fx.entityLive == 0);
    time += 3000;
  }

  // with the stock pieces, and with the ElectroGib, a hit bleeds none
  for (const char* gibs : {"0", "2"})
  {
    world.cvars["cg_newGibs"] = gibs;
    world.begin(time);
    FX_HitDrops(wound, WP_ROCKET_LAUNCHER);
    world.end();
    CHECK(fx.entityLive == 0);
    time += 100;
  }
  CHECK(fx.warned == 0);
}

// What a rail knocks out of the far side of a body (player/railBlood): a thin
// stream along the beam, eighteen drops of which every third leaves a stain,
// and eight small ones ahead of it. It does not depend on cg_newGibs: the
// cgame asks for it wherever a rail goes through a body.
TEST_CASE("fx: the shipped rail blood is a stream out of the far side of the body", "[cgame][fx]")
{
  const std::string player = assetFile("fx_player.fx");
  const vec3_t out = {0.0f, 0.0f, 100.0f};
  const vec3_t beam = {0.0f, 0.0f, -1.0f};
  int time = 1000;

  REQUIRE_FALSE(player.empty());
  World world("", player);

  world.floorZ = 0.0f;

  INFO(joined(world.printed));
  REQUIRE(FX_Active(fxCommon.railBlood));

  for (const char* gibs : {"0", "1", "2"})
  {
    int stains = 0;
    int drops = 0;
    int latest = 0;

    world.cvars["cg_newGibs"] = gibs;
    FX_Reset();
    world.begin(time);
    FX_GibsRailBlood(out, beam);
    world.end();
    REQUIRE(fx.entityLive == 26);

    // all out of one place, down the beam; the last of them leaves 70 ms after
    // the first
    for (fxEntity_t* drop = fx.entityActive; drop; drop = drop->next)
    {
      drops++;
      CHECK(drop->origin[2] == Catch::Approx(100.0f));
      CHECK(drop->velocity[2] < 0.0f);
      CHECK(drop->startTime >= time);
      latest = (drop->startTime > latest) ? drop->startTime : latest;
    }
    CHECK(drops == 26);
    CHECK(latest <= time + 70);

    // they come down the beam and end on the floor: every third of each group
    // with a stain, six and three
    for (int step = 50; step <= 2500; step += 50)
    {
      world.frame(time + step);
      stains += world.marks;
    }
    INFO("cg_newGibs " << gibs);
    CHECK(stains == 9);
    CHECK(fx.entityLive == 0);
    time += 4000;
  }
  CHECK(fx.warned == 0);
}

// A bullet hits a wall: the sheaf of hot sparks the mod ships with flies back
// off the wall, falls, lies still on the floor and leaves an ember there. Not
// one goes into the wall or under the floor, whatever the floor is made of:
// one brush, a thin one, tiles with seams, or a curved surface.
TEST_CASE("fx: the sparks of a bullet fall to the floor and go out", "[cgame][fx]")
{
  const std::string weapons = assetFile("fx_weapons.fx");

  REQUIRE_FALSE(weapons.empty());

  const struct
  {
    const char* name;
    float thick;              // of the brush the floor is made of
    float tile;               // the floor is laid in tiles this wide, with seams
    bool patch;               // the floor is a curved surface: a patch has no inside
  } floors[] = {
    {"one brush, thick", 128.0f, 0.0f, false},
    {"one brush, thin", 4.0f, 0.0f, false},
    {"tiles a unit wide", 32.0f, 1.0f, false},
    {"a patch", 0.0f, 0.0f, true},
  };

  for (const int weapon : {WP_MACHINEGUN, WP_SHOTGUN})
  {
    for (const auto& floor : floors)
    {
      INFO("weapon " << weapon << ", floor of " << floor.name);
      World world(weapons);
      const int flare = world.handle("flareShader");
      const vec3_t origin = {500.0f - FX_OFF_SURFACE, 0.0f, 60.0f};
      const vec3_t out = {-1.0f, 0.0f, 0.0f};
      int time;

      INFO(joined(world.printed));
      REQUIRE(FX_Active(fxWeapons[weapon].impact));

      // the wall has its face at 500, the floor is at 0: the hit 60 above it
      world.wallX = 500.0f;
      world.floorZ = 0.0f;
      world.floorThick = floor.thick;
      world.floorTile = floor.tile;
      world.floorPatch = floor.patch;

      world.begin(1000);
      CHECK(FX_Impact(weapon, -1, origin, out));
      world.end();

      // the sheaf, on its way out of the wall: one streak behind every spark
      int sparks = 0;

      INFO(joined(world.printed));
      for (const fxEntity_t* entity = fx.entityActive; entity; entity = entity->next)
      {
        if (!(entity->emitter->flags & FX_EMIT_TRACE))
        {
          // the flash of the bullet and the light do not move
          continue;
        }
        INFO("spark " << sparks);
        sparks++;
        CHECK(DotProduct(entity->velocity, out) > 0.0f);
      }
      CHECK(sparks == 9);
      CHECK(world.polys() == 9);

      // white hot
      for (const polyVert_t& vert : world.polyVerts)
      {
        CHECK(vert.modulate[0] == 255);
        CHECK(vert.modulate[1] == 255);
        CHECK(vert.modulate[2] == 229);
      }
      CHECK(world.lights.size() == 1);

      // the embers, by where on the floor each lies
      struct Ember
      {
        int first = 0;            // the frame it appeared in
        int last = 0;             // the last frame it was seen in
        int start = 0;            // how bright it was when it appeared
        int brightness = 0;       // how bright it is now
        float radius = 0.0f;
      };
      std::map<std::pair<float, float>, Ember> embers;

      for (time = 1020; time <= 2800; time += 20)
      {
        world.begin(time);
        world.end();

        INFO("time " << time);
        int flying = 0;
        int lying = 0;

        for (const fxEntity_t* entity = fx.entityActive; entity; entity = entity->next)
        {
          if (!(entity->emitter->flags & FX_EMIT_TRACE))
          {
            continue;
          }

          if (entity->flags & FX_ENT_STATIONARY)
          {
            // It came down: on the floor, with no speed left, and this is its
            // last frame. From where it lies an ember must appear, this frame.
            lying++;
            CHECK(entity->origin[2] == Catch::Approx(FX_OFF_SURFACE).margin(0.01f));
            CHECK(VectorLength(entity->velocity) == 0.0f);
            CHECK((entity->flags & FX_ENT_DEAD) != 0);
            const auto where = std::make_pair(entity->origin[0], entity->origin[1]);

            CHECK_FALSE(embers.count(where));
            embers[where];
            continue;
          }

          // In flight. Where the spark is: as far as it got since where it last
          // bounced, on its parabola. It never is in the wall or under the floor.
          flying++;
          const float since = (float)(time - entity->startTime) * 0.001f - entity->moveTime;
          const float gravity = entity->emitter->gravity;
          vec3_t at, way, toIt, across;

          VectorMA(entity->origin, since, entity->velocity, at);
          at[2] -= since * since * gravity;
          VectorCopy(entity->velocity, way);
          way[2] -= 2 * since * gravity;
          const float longest = 4.0f + VectorNormalize(way) * 0.025f;

          INFO("the spark is at " << at[0] << " " << at[1] << " " << at[2]);
          CHECK(at[0] <= origin[0] + 0.001f);
          // The surface of the floor is at 0. What the engine leaves between a
          // hit and the floor is above that, and the spark is never under it.
          CHECK(at[2] >= -0.01f);

          // Its streak: as wide as it is, and from where the spark is back along
          // the way it goes, never ahead of it
          int streaks = 0;
          for (size_t first = 0; first + 3 < world.polyVerts.size(); first += 4)
          {
            bool behind = true;

            for (size_t i = first; i < first + 4 && behind; i++)
            {
              float along;

              VectorSubtract(world.polyVerts[i].xyz, at, toIt);
              along = DotProduct(toIt, way);
              VectorMA(toIt, -along, way, across);
              behind = (along <= 1.3f && along >= -longest - 1.3f
                        && VectorLengthSquared(across) <= 1.3f * 1.3f);
            }
            streaks += behind ? 1 : 0;
          }
          INFO("streaks behind this spark " << streaks);
          CHECK(streaks >= 1);
        }
        CHECK(world.polys() == flying);

        // Every ember lies where a spark came down, lifted off the floor by
        // most of its size, so that it is not half sunk in it
        for (const refEntity_t& ent : world.entities)
        {
          if (ent.reType != RT_SPRITE)
          {
            continue;
          }
          const auto where = std::make_pair(ent.origin[0], ent.origin[1]);

          INFO("ember at " << where.first << " " << where.second);
          REQUIRE(embers.count(where));
          CHECK(ent.customShader == flare);

          const fxEntity_t* spark = nullptr;

          for (const fxEntity_t* entity = fx.entityActive; entity; entity = entity->next)
          {
            if ((entity->emitter->flags & FX_EMIT_TRACE) && (entity->flags & FX_ENT_STATIONARY)
                && entity->origin[0] == where.first && entity->origin[1] == where.second)
            {
              spark = entity;
            }
          }

          Ember& ember = embers[where];
          const int brightness = ent.shaderRGBA[0] + ent.shaderRGBA[1] + ent.shaderRGBA[2];

          if (ember.first)
          {
            ember.last = time;
          }
          else
          {
            REQUIRE(spark != nullptr);
            ember.first = time;
            ember.start = brightness;
            ember.radius = ent.radius;
            CHECK(ent.origin[2] == Catch::Approx(spark->origin[2] + 0.6f * ent.radius).margin(0.01f));
            // glowing when it appears, orange and yellow
            CHECK(brightness > 200);
          }
          ember.brightness = brightness;
        }

        // the ember of a spark that came down this frame is there this frame
        for (const auto& entry : embers)
        {
          INFO("spark came down at " << entry.first.first << " " << entry.first.second);
          CHECK(entry.second.first != 0);
        }
      }

      // Most of the sheaf came down on the floor. Every spark that did left one
      // ember where it lay: big enough to be seen, glowing for a moment, and
      // out at the end of it.
      INFO(joined(world.printed));
      INFO("came down " << embers.size() << " of " << sparks);
      CHECK(embers.size() >= 6);
      for (const auto& entry : embers)
      {
        const Ember& ember = entry.second;

        INFO("ember at " << entry.first.first << " " << entry.first.second);
        CHECK(ember.first != 0);
        // a third of a second to three quarters of one
        CHECK(ember.last - ember.first >= 320);
        CHECK(ember.last - ember.first <= 720);
        CHECK(ember.radius >= 4.0f);
        CHECK(ember.radius <= 8.0f);
        CHECK(ember.brightness < ember.start / 2);
      }

      // and long after the longest life of a spark nothing is left
      CHECK(fx.entityLive == 0);
      CHECK(world.entities.empty());
      CHECK(world.polys() == 0);
      CHECK(world.lights.empty());
      CHECK(fx.warned == 0);
    }
  }
}

// The shaft comes back to its impact script every frame that it is on a
// wall: the local player's by the prediction, and the server tells of every
// shaft with events that carry neither the weapon nor who fired. So it does
// not throw sparks every frame, but ten times a second at each place of its
// own, and it leaves a hot spot: white hot while the shaft stays, cooling to
// nothing in a moment after it leaves. What the prediction and the server
// tell of one shaft is one shaft.
TEST_CASE("fx: the lightning on a wall throws sparks by the handful and leaves a hot spot", "[cgame][fx]")
{
  const std::string weapons = assetFile("fx_weapons.fx");

  REQUIRE_FALSE(weapons.empty());

  World world(weapons);
  const int shafts = 3;
  const int frame = 8;                      // the local player's shaft comes in 125 times a second
  const int told = 32;                      // what the server tells of comes in every fourth frame
  const vec3_t out = {-1.0f, 0.0f, 0.0f};
  const vec3_t at[3] = {{500.0f - FX_OFF_SURFACE, 200.0f, 60.0f},      // ours
                        {500.0f - FX_OFF_SURFACE, -200.0f, 60.0f},    // theirs
                        {500.0f - FX_OFF_SURFACE, -600.0f, 60.0f}};
  int time;

  // what a shaft did at its spot
  struct Spot
  {
    int handfuls = 0;         // how often it threw sparks
    int lastHandful = 0;      // when it threw the last
    int patches = 0;          // the hot patches alive in this frame
    int fresh = 0;            // so the white hot ones, left in this frame
    int lastFresh = 0;
    int heat = 0;             // the red of them all, added up
    int lastHeat = 0;
    int hottest = 0;          // the heat while the shaft stayed to the last
  };
  Spot spot[3];
  int mostLive = 0;

  INFO(joined(world.printed));
  REQUIRE(FX_Active(fxWeapons[WP_LIGHTNING].impact));

  // the wall has its face at 500, the floor is at 0: the shafts land 60 above it
  world.wallX = 500.0f;
  world.floorZ = 0.0f;
  // a floor of thin tiles a unit wide: the worst there is for what comes down on it
  world.floorThick = 4.0f;
  world.floorTile = 1.0f;

  // a second on the wall, and then 2.2 without it: longer than a spark may
  // fly and an ember after it may glow
  for (time = 1000; time < 4200; time += frame)
  {
    const bool on = time < 2000;
    const bool byServer = on && (time - 1000) % told == 0;
    int thrown[3] = {0, 0, 0};

    world.begin(time);
    if (on)
    {
      // ours, as the prediction knows it every frame
      CHECK(FX_Impact(WP_LIGHTNING, 7, at[0], out));
      if (byServer)
      {
        // what the server tells of: ours once more, and theirs
        for (int s = 0; s < shafts; s++)
        {
          INFO("shaft " << s << ", time " << time);
          CHECK(FX_Impact(WP_NONE, 0, at[s], out));
        }
      }
    }
    world.end();

    INFO("time " << time << ", on " << on);

    // the sound and the mark are of every call, as without the scripts
    CHECK(world.sounds.size() == (size_t)(on ? (byServer ? 1 + shafts : 1) : 0));
    CHECK(world.marks == (on ? (byServer ? 1 + shafts : 1) : 0));
    // one burst of light for every handful, gone before the next
    CHECK(world.lights.size() <= (size_t)shafts);
    mostLive = (fx.entityLive > mostLive) ? fx.entityLive : mostLive;

    for (int s = 0; s < shafts; s++)
    {
      spot[s].patches = 0;
      spot[s].fresh = 0;
      spot[s].heat = 0;
    }

    for (const fxEntity_t* entity = fx.entityActive; entity; entity = entity->next)
    {
      if ((entity->emitter->flags & FX_EMIT_TRACE) && entity->startTime == time)
      {
        // thrown in this frame, from the spot where it began
        for (int s = 0; s < shafts; s++)
        {
          thrown[s] += (entity->origin[1] == at[s][1]) ? 1 : 0;
        }
      }
    }

    // A hot patch lies flat on the wall, as wide as the spot, around where
    // the shaft lands. The streaks of the sparks leave the wall from there.
    for (size_t first = 0; first + 3 < world.polyVerts.size(); first += 4)
    {
      for (int s = 0; s < shafts; s++)
      {
        bool patch = true;

        for (size_t i = first; i < first + 4 && patch; i++)
        {
          const polyVert_t& vert = world.polyVerts[i];

          patch = (std::fabs(vert.xyz[0] - at[s][0]) < 0.01f
                   && std::fabs(vert.xyz[1] - at[s][1]) < 13.01f
                   && std::fabs(vert.xyz[2] - at[s][2]) < 13.01f);
        }
        if (!patch)
        {
          continue;
        }

        const polyVert_t& vert = world.polyVerts[first];

        spot[s].patches++;
        spot[s].heat += vert.modulate[0];
        // white hot, and as dark as one patch is on its own
        spot[s].fresh += (vert.modulate[0] == 50 && vert.modulate[1] == 50
                          && vert.modulate[2] == 45) ? 1 : 0;
      }
    }

    for (int s = 0; s < shafts; s++)
    {
      Spot& here = spot[s];
      // ours is looked at every frame, theirs only when the server tells of it
      const int between = (s == 0) ? 48 : 64;

      INFO("shaft " << s << ": " << here.patches << " patches, " << here.fresh
                    << " fresh, heat " << here.heat);

      // sparks by the handful of nine, and never two handfuls within a tenth of a second
      if (thrown[s])
      {
        if (here.lastHandful)
        {
          CHECK(time - here.lastHandful >= 96);
        }
        here.lastHandful = time;
        here.handfuls++;
        CHECK(thrown[s] == 9);
      }

      if (on)
      {
        // while the shaft stays there is a hot spot, and every few hundredths
        // of a second a white hot patch joins it
        CHECK(here.patches >= 1);
        CHECK(here.patches <= 16);
        if (here.fresh)
        {
          if (here.lastFresh)
          {
            CHECK(time - here.lastFresh >= 32);
            CHECK(time - here.lastFresh <= between);
          }
          here.lastFresh = time;
        }
        else
        {
          CHECK(here.lastFresh != 0);
          CHECK(time - here.lastFresh <= between);
        }
        here.hottest = here.heat;
      }
      else
      {
        // the shaft is gone: nothing new comes, and what it left cools from frame to frame
        CHECK(thrown[s] == 0);
        CHECK(here.fresh == 0);
        CHECK(here.heat <= here.lastHeat);
        if (time >= 2000 + 608)
        {
          CHECK(here.patches == 0);
        }
      }
      here.lastHeat = here.heat;
    }
  }

  INFO(joined(world.printed));
  for (int s = 0; s < shafts; s++)
  {
    INFO("shaft " << s << ": " << spot[s].handfuls << " handfuls, hottest " << spot[s].hottest);

    // ten handfuls in the second: each shaft of its own, and ours not twice
    CHECK(spot[s].handfuls >= 9);
    CHECK(spot[s].handfuls <= 11);
    // the patches on top of each other are several times a single one
    CHECK(spot[s].hottest >= 5 * 50);
  }

  // three shafts are no flood, and seconds after all of it is gone
  INFO("most alive " << mostLive);
  CHECK(mostLive < 150 * shafts);
  CHECK(fx.entityLive == 0);
  CHECK(world.polys() == 0);
  CHECK(world.lights.empty());
  CHECK(fx.warned == 0);
}

// What the one who shot carries is there for a script to tell a quad shot
// from any other. The script is the rocket impact as it was written out when
// the scripts were explained: the explosion the mod itself shows, and for
// quad that one 60 per cent of the way to light blue, and a ring.
TEST_CASE("fx: an impact can tell a quad shot", "[cgame][fx]")
{
  const std::string impact =
      "weapon/rocket/impact {\n"
      "	vibrate 70\n"
      "	sound	sound/weapons/rocket/rocklx1a.wav\n"
      "\n"
      "	// след на стене\n"
      "	shader gfx/damage/burn_med_mrk\n"
      "	size	64\n"
      "	decal\n"
      "\n"
      "	// спрайт взрыва: какой он у самого мода\n"
      "	if cg_newRocket {\n"
      "		shader rocketExplosionNew\n"
      "	} else {\n"
      "		shader rocketExplosion\n"
      "	}\n"
      "	color 1 0.75 0\n"
      "\n"
      "	// с квадом: шейдер, который красится цветом эффекта, на 60% в голубой\n"
      "	if parentquad {\n"
      "		shader beFxRocketExplosion\n"
      "		colorBlend 0.6 { 1 1 1  0.45 0.75 1 }\n"
      "	}\n"
      "	emitter 1 {\n"
      "		sprite\n"
      "		// а свет гаснет за первую половину жизни\n"
      "		size 300 * clip(2 - 2 * lerp)\n"
      "		light\n"
      "	}\n"
      "\n"
      "	// с квадом: расширяющееся кольцо\n"
      "	if parentquad {\n"
      "		emitter 0.5 {\n"
      "			shader beFxBeam\n"
      "			red 0.25\n"
      "			green 0.55\n"
      "			blue 1\n"
      "			alpha 1 - lerp\n"
      "			size 6\n"
      "			rotate 70\n"
      "			t0 30 + lerp * 250\n"
      "			copy origin v2\n"
      "			repeat 24 {\n"
      "				copy v2 origin\n"
      "				v00 t0 * cos(loop * 360)\n"
      "				v01 t0 * sin(loop * 360)\n"
      "				v02 0\n"
      "				v10 t0 * cos(loop * 360 + 15)\n"
      "				v11 t0 * sin(loop * 360 + 15)\n"
      "				v12 0\n"
      "				add v0 origin v0\n"
      "				add v1 origin v1\n"
      "				sub v1 v0 dir\n"
      "				copy v0 origin\n"
      "				beam\n"
      "			}\n"
      "			copy v2 origin\n"
      "		}\n"
      "	}\n"
      "}\n";
  const int shooter = 3;

  // what a player carries is not the world's to keep: it is given back
  struct Powerups
  {
    int client;
    int saved;

    ~Powerups() { cg_entities[client].currentState.powerups = saved; }
  } powerups {shooter, cg_entities[shooter].currentState.powerups};

  World world(impact);
  vec3_t origin {100.0f, 0.0f, 0.0f};
  vec3_t normal {0.0f, 0.0f, 1.0f};
  const int boom = world.handle("rocketExplosion");
  const int boomNew = world.handle("rocketExplosionNew");
  const int tinted = world.handle("beFxRocketExplosion");

  INFO(joined(world.printed));
  REQUIRE(FX_Active(fxWeapons[WP_ROCKET_LAUNCHER].impact));

  // an ordinary shot: the mark, the explosion the mod shows, warm, and its light
  cg_entities[shooter].currentState.powerups = 0;
  world.begin(1000);
  CHECK(FX_Impact(WP_ROCKET_LAUNCHER, shooter, origin, normal));
  world.end();

  INFO(joined(world.printed));
  CHECK(world.marks == 1);
  REQUIRE(world.entities.size() == 1);
  CHECK(world.entities[0].customShader == boom);
  CHECK(world.entities[0].shaderRGBA[0] == 255);
  CHECK(world.entities[0].shaderRGBA[1] == 191);
  CHECK(world.entities[0].shaderRGBA[2] == 0);
  REQUIRE(world.lights.size() == 1);
  CHECK(world.lights[0].g == Catch::Approx(191.0f / 255));
  CHECK(world.polys() == 0);

  // the same, with the new rocket of the mod on: the explosion of the new rocket
  world.cvars["cg_newRocket"] = "1";
  world.begin(2000);
  CHECK(FX_Impact(WP_ROCKET_LAUNCHER, shooter, origin, normal));
  world.end();
  REQUIRE(world.entities.size() == 1);
  CHECK(world.entities[0].customShader == boomNew);

  // the shot with quad: the explosion 60 per cent of the way to light blue, the light with it
  world.cvars["cg_newRocket"] = "0";
  cg_entities[shooter].currentState.powerups = 1 << PW_QUAD;
  world.begin(3000);
  CHECK(FX_Impact(WP_ROCKET_LAUNCHER, shooter, origin, normal));
  world.end();

  INFO(joined(world.printed));
  CHECK(world.marks == 1);
  REQUIRE(world.entities.size() == 1);
  CHECK(world.entities[0].customShader == tinted);
  CHECK(world.entities[0].shaderRGBA[0] == 170);
  CHECK(world.entities[0].shaderRGBA[1] == 216);
  CHECK(world.entities[0].shaderRGBA[2] == 255);
  CHECK(world.entities[0].shaderRGBA[3] == 255);
  REQUIRE(world.lights.size() == 1);
  CHECK(world.lights[0].r == Catch::Approx(170.0f / 255));
  CHECK(world.lights[0].g == Catch::Approx(216.0f / 255));
  CHECK(world.lights[0].b == 1.0f);

  // and the ring: 24 pieces, three planes each
  REQUIRE(world.polys() == 24 * 3);
  for (const polyVert_t& vert : world.polyVerts)
  {
    const float distance = Distance(vert.xyz, origin);
    CHECK(distance >= 27.0f);
    CHECK(distance <= 33.0f);
  }

  world.frame(3600);
  CHECK(world.polys() == 0);
  CHECK(fx.warned == 0);
}

// A missile in flight says who fired it, and the event of its hit on a player
// does not: so the one is kept for the other.
TEST_CASE("fx: who fired a missile is kept for its hit", "[cgame][fx]")
{
  CHECK(FX_MissileShooter(200) == -1);

  FX_MissileSeen(200, 7);
  CHECK(FX_MissileShooter(200) == 7);

  // seen again as the missile of no one: the one from before is not kept
  FX_MissileSeen(200, -1);
  CHECK(FX_MissileShooter(200) == -1);

  // out of range is not written, and not read
  FX_MissileSeen(-1, 4);
  FX_MissileSeen(MAX_GENTITIES, 4);
  CHECK(FX_MissileShooter(-1) == -1);
  CHECK(FX_MissileShooter(MAX_GENTITIES) == -1);
}

// fxStats tells what became of the particles that trace, since the last
// fxStats: one that came to rest, one born in the floor, one that was under
// the floor it had bounced on. A particle without a trace is none of it.
// A particle is counted when it ends: a spark ends as soon as it lies still.
TEST_CASE("fx: fxStats tells what became of the particles that trace", "[cgame][fx]")
{
  World world("t {\nemitter 0.6 {\nmoveBounce 800 0.4\nsprite\n}\n}"
              "u {\nemitter 0.6 {\nmoveGravity 800\nsprite\n}\n}");
  const fxHandle_t t = world.script("t");
  const fxHandle_t u = world.script("u");
  const auto lying = []()
  {
    for (const fxEntity_t* e = fx.entityActive; e; e = e->next)
    {
      if ((e->emitter->flags & FX_EMIT_TRACE) && (e->flags & FX_ENT_STATIONARY))
      {
        return true;
      }
    }
    return false;
  };
  fxParent_t parent = World::parentAt(0, 0, 20);
  int time;

  INFO(joined(world.printed));
  REQUIRE(FX_Active(t));
  REQUIRE(FX_Active(u));

  // the floor is at 0
  world.floorZ = 0.0f;

  // one falls on it, one has no trace and falls through it, one is born in it
  parent.flags |= FXP_VELOCITY;
  VectorSet(parent.velocity, 0.0f, 0.0f, -100.0f);
  world.begin(1000);
  FX_Run(t, &parent, nullptr);
  FX_Run(u, &parent, nullptr);
  parent.origin[2] = -20.0f;
  FX_Run(t, &parent, nullptr);
  world.end();
  CHECK(fx.stats.born == 2);

  // the one born in the floor ends with its first trace
  world.frame(1020);
  CHECK(fx.stats.buried == 1);
  CHECK(fx.stats.rest == 0);
  CHECK(fx.stats.through == 0);

  // a second falls on the floor
  parent.origin[0] = 100.0f;
  parent.origin[2] = 20.0f;
  world.begin(1120);
  FX_Run(t, &parent, nullptr);
  world.end();
  CHECK(fx.stats.born == 3);

  // the first bounces and lies still: it is counted when its life is over
  time = 1140;
  for (; time <= 1500 && !lying(); time += 20)
  {
    world.frame(time);
  }
  INFO("the first lies still by " << time);
  CHECK(lying());
  CHECK(fx.stats.rest == 0);
  CHECK(fx.stats.inflight == 0);
  CHECK(fx.stats.through == 0);

  // The second has bounced too and is in the air above the floor. The floor is
  // taken from under it, as an edge would take it
  for (; time <= 1360; time += 20)
  {
    world.frame(time);
  }
  CHECK(fx.stats.through == 0);
  world.floorZ = 1e9f;
  for (; time <= 2200; time += 20)
  {
    world.frame(time);
  }

  INFO(joined(world.printed));
  CHECK(fx.stats.born == 3);
  CHECK(fx.stats.through == 1);
  CHECK(fx.stats.inflight == 1);
  CHECK(fx.stats.rest == 1);
  CHECK(fx.stats.buried == 1);
  CHECK(fx.entityLive == 0);

  // and it is told, and the count starts over
  world.printed.clear();
  FX_Stats();
  const std::string printed = joined(world.printed);

  CHECK(printed.find("3 born") != std::string::npos);
  CHECK(printed.find("1 came to rest") != std::string::npos);
  CHECK(printed.find("1 ended where their trace began in something solid") != std::string::npos);
  CHECK(printed.find("1 had their life over") != std::string::npos);
  CHECK(printed.find("1 were under a floor they had bounced on") != std::string::npos);
  CHECK(fx.stats.born == 0);
  CHECK(fx.stats.through == 0);
  CHECK(fx.warned == 0);
}

// The server tells of an impact to the unit: a bullet into a floor is told of
// on the floor itself. The script gets the point a hair in front of what was
// hit, as the client's own trace gives it, and the sparks land where they come
// down all the same.
TEST_CASE("fx: an impact the server tells of to the unit lies a hair in front of what was hit", "[cgame][fx]")
{
  const std::string weapons = assetFile("fx_weapons.fx");
  const vec3_t up = {0.0f, 0.0f, 1.0f};
  const vec3_t out = {-1.0f, 0.0f, 0.0f};

  // where a bullet into the floor is told of: as the client's own trace has
  // it, to the unit on the floor, and to the unit in it
  for (const float told : {0.125f, 0.0f, -0.5f})
  {
    INFO("told of at floor + " << told);
    World world(weapons);
    const vec3_t origin = {300.0f, 0.0f, told};

    world.floorZ = 0.0f;
    world.floorThick = 128.0f;

    world.begin(1000);
    CHECK(FX_Impact(WP_MACHINEGUN, -1, origin, up));
    world.end();

    // the sparks begin a hair above the floor, wherever the bullet was told of
    int sparks = 0;

    INFO(joined(world.printed));
    for (const fxEntity_t* e = fx.entityActive; e; e = e->next)
    {
      if (!(e->emitter->flags & FX_EMIT_TRACE))
      {
        continue;
      }
      sparks++;
      CHECK(e->origin[2] == Catch::Approx(FX_OFF_SURFACE).margin(1e-4f));
      // up into the air
      CHECK(e->velocity[2] > 0.0f);
    }
    CHECK(sparks == 9);

    for (int time = 1020; time <= 2500; time += 20)
    {
      world.frame(time);
    }

    // and all of them come down on the floor and lie still there
    CHECK(fx.stats.born == 9);
    CHECK(fx.stats.rest == 9);
    CHECK(fx.stats.buried == 0);
    CHECK(fx.stats.inflight == 0);
    CHECK(fx.stats.through == 0);
    CHECK(fx.warned == 0);
  }

  // a wall that is told of on itself: a hair in front of it
  {
    INFO("a wall told of on itself");
    World world(weapons);
    const vec3_t origin = {500.0f, 0.0f, 60.0f};
    int sparks = 0;

    world.wallX = 500.0f;
    world.begin(1000);
    CHECK(FX_Impact(WP_MACHINEGUN, -1, origin, out));
    world.end();

    for (const fxEntity_t* e = fx.entityActive; e; e = e->next)
    {
      if (!(e->emitter->flags & FX_EMIT_TRACE))
      {
        continue;
      }
      sparks++;
      CHECK(e->origin[0] == Catch::Approx(500.0f - FX_OFF_SURFACE).margin(1e-4f));
    }
    CHECK(sparks == 9);
  }

  // a point with nothing behind it within reach is left where it is
  {
    INFO("a point in the open");
    World world(weapons);
    const vec3_t origin = {300.0f, 0.0f, 60.0f};
    int sparks = 0;

    world.begin(1000);
    CHECK(FX_Impact(WP_MACHINEGUN, -1, origin, up));
    world.end();

    for (const fxEntity_t* e = fx.entityActive; e; e = e->next)
    {
      if (!(e->emitter->flags & FX_EMIT_TRACE))
      {
        continue;
      }
      sparks++;
      for (int i = 0; i < 3; i++)
      {
        CHECK(e->origin[i] == Catch::Approx(origin[i]).margin(1e-4f));
      }
    }
    CHECK(sparks == 9);
  }
}

// A particle born on a floor, or in it, gets up, and when it comes back down
// it bounces off the floor like any other: it is not taken for one that begins
// in solid, and ends there. The bounce is a true one: at the speed it had.
TEST_CASE("fx: a particle born on a floor bounces off it when it comes back", "[cgame][fx]")
{
  World world("t {\nemitter 1 {\nmoveBounce 800 0.4\nsprite\n}\n}");
  const fxHandle_t t = world.script("t");
  fxParent_t parent = World::parentAt(0, 0, 0);
  int time;

  INFO(joined(world.printed));
  REQUIRE(FX_Active(t));

  // the floor is at 0
  world.floorZ = 0.0f;
  parent.flags |= FXP_VELOCITY;
  VectorSet(parent.velocity, 0.0f, 0.0f, 300.0f);

  for (const float born : {0.0f, -0.5f})
  {
    INFO("born at floor + " << born);
    FX_Reset();
    parent.origin[0] += 100.0f;
    parent.origin[2] = born;

    world.begin(1000);
    FX_Run(t, &parent, nullptr);
    world.end();

    // up, and never under the floor while it rises
    for (time = 1020; time <= 1360; time += 20)
    {
      world.frame(time);
      INFO("time " << time);
      REQUIRE(fx.entityLive == 1);
      const fxEntity_t* e = fx.entityActive;
      const float since = (float)(time - e->startTime) * 0.001f - e->moveTime;
      const float z = e->origin[2] + since * e->velocity[2] - since * since * e->emitter->gravity;

      CHECK(z >= born - 0.01f);
    }

    // back at the floor: bounced, with 300 come down and 40 per cent of it kept
    world.frame(1380);
    REQUIRE(fx.entityLive == 1);
    CHECK(fx.entityActive->velocity[2] == Catch::Approx(120.0f).margin(3.0f));
    CHECK(fx.entityActive->origin[2] == Catch::Approx(FX_OFF_SURFACE).margin(1e-3f));
    CHECK(fx.stats.buried == 0);

    // and it settles there
    for (time = 1400; time <= 1900; time += 20)
    {
      world.frame(time);
    }
    INFO(joined(world.printed));
    REQUIRE(fx.entityLive == 1);
    CHECK((fx.entityActive->flags & FX_ENT_STATIONARY) != 0);
    CHECK(fx.entityActive->origin[2] == Catch::Approx(FX_OFF_SURFACE).margin(1e-3f));
    CHECK(fx.stats.buried == 0);
    CHECK(fx.stats.through == 0);
    CHECK(fx.warned == 0);
  }
}

// the particles alive that trace their way: the pieces of a body. The puffs of
// blood a piece leaves behind do not
int piecesLive()
{
  int count = 0;

  for (fxEntity_t* entity = fx.entityActive; entity; entity = entity->next)
  {
    count += (entity->emitter->flags & FX_EMIT_TRACE) ? 1 : 0;
  }
  for (fxEntity_t* entity = fx.entityNew; entity; entity = entity->next)
  {
    count += (entity->emitter->flags & FX_EMIT_TRACE) ? 1 : 0;
  }
  return count;
}

// The player's word stands: with gibs or blood off the script makes no pieces
// either, and the caller goes on to its own, which makes none.
TEST_CASE("fx: no pieces from a script with gibs or blood off", "[cgame][fx]")
{
  const std::string player = assetFile("fx_player.fx");
  const vec3_t origin = {0.0f, 0.0f, 40.0f};
  const vec3_t velocity = {100.0f, 0.0f, 50.0f};
  int key = 0;
  int time;

  REQUIRE_FALSE(player.empty());
  World world("", player);

  INFO(joined(world.printed));
  REQUIRE(FX_Active(fxCommon.gibbed));

  entityState_t body {};

  VectorCopy(velocity, body.pos.trDelta);
  cg_gibs.integer = 1;
  com_blood.integer = 1;
  world.begin(1000);
  CHECK(FX_Gibbed(origin, &body, qfalse, &key));
  world.end();
  // nine pieces, and behind them already the first puffs of their blood
  CHECK(piecesLive() == 9);
  CHECK(fx.entityLive == 18);

  time = 1100;
  for (const int off : {0, 1})
  {
    // gibs off, then gibs on and blood off
    cg_gibs.integer = off;
    com_blood.integer = 1 - off;
    INFO("cg_gibs " << cg_gibs.integer << ", com_blood " << com_blood.integer);
    FX_Reset();
    world.begin(time);
    CHECK_FALSE(FX_Gibbed(origin, &body, qfalse, &key));
    world.end();
    CHECK(fx.entityLive == 0);
    time += 100;
  }

  // and both on again: the pieces are the script's again
  cg_gibs.integer = 1;
  com_blood.integer = 1;
  world.begin(time);
  CHECK(FX_Gibbed(origin, &body, qfalse, &key));
  world.end();
  CHECK(piecesLive() == 9);
  CHECK(fx.warned == 0);
}

// ===== what the scripts need for the pieces and the blood of a body =====

// the intensities of the lights of the frame, smallest first
std::vector<float> lightSizes(const World& world)
{
  std::vector<float> sizes;

  for (const World::Light& light : world.lights)
  {
    sizes.push_back(light.intensity);
  }
  std::sort(sizes.begin(), sizes.end());
  return sizes;
}

// the pitch a model is turned to, from its axes: 0 to 90 degrees
float pitchOf(const vec3_t* axis)
{
  return std::asin(-axis[0][2]) * 180.0f / M_PI;
}

// the particle that lies within a few units of a place, nullptr when there is none
fxEntity_t* particleAt(float x, float y)
{
  for (fxEntity_t* entity = fx.entityActive; entity; entity = entity->next)
  {
    if (std::fabs(entity->origin[0] - x) < 5.0f && std::fabs(entity->origin[1] - y) < 5.0f)
    {
      return entity;
    }
  }
  return nullptr;
}

// delay <seconds>: the particle of the next emitter is born that late, and
// counts its life from there. The emitter after it is not delayed: the delay
// was for one emitter, every one brings its own.
TEST_CASE("fx: delay is for the next emitter alone", "[cgame][fx]")
{
  World world("d {\n"
              "delay 0.5\n"
              "emitter 0.2 {\nsize 1\nlight\n}\n"
              "emitter 0.2 {\nsize 2\nlight\n}\n"
              "repeat 3 {\n"
              "delay loop * 0.2\n"
              "emitter 0.1 {\nsize 3\nlight\n}\n"
              "}\n"
              "}");
  fxHandle_t d = world.script("d");

  INFO(joined(world.printed));
  REQUIRE(FX_Active(d));

  // born together: the one without a delay, and the first of the staggered ones
  world.frame(d, 1000, World::parentAt(0, 0, 0));
  CHECK(lightSizes(world) == std::vector<float> {2.0f, 3.0f});

  // 0.17 s on: the staggered ones come out one every 0.067 s, each for its 0.1 s
  world.frame(1170);
  CHECK(lightSizes(world) == std::vector<float> {2.0f, 3.0f});

  // what was born at once is over, and what was delayed is not there yet
  world.frame(1250);
  CHECK(world.lights.empty());

  // half a second after the rest: there it is, for its whole life from then
  world.frame(1550);
  CHECK(lightSizes(world) == std::vector<float> {1.0f});
  world.frame(1700);
  CHECK(world.lights.empty());
  CHECK(fx.entityLive == 0);
  CHECK(fx.warned == 0);
}

// moveDrag <seconds> <fall> <gravity>: the velocity is a way, covered ever more
// slowly, all of it in the first so many seconds; what follows is settling
// over the life, and the gravity. With an impact block the particle ends where
// it meets the world, and the block runs right there.
TEST_CASE("fx: moveDrag covers a way ever more slowly, and ends on what it meets", "[cgame][fx]")
{
  World world("w {\nshader puff\nemitter 1 {\nmoveDrag 0.25 40 0\nsprite\n}\n}"
              "g {\nshader puff\nemitter 1 {\nmoveDrag 0.25 0 400\nsprite\n}\n}"
              "d {\nshader puff\nemitter 2 {\nmoveDrag 0.25 0 400\nsprite\n"
              "impact 0 {\nshader mark\nsize 5\ncolor 1 0 0\ndecal\nlight\n}\n}\n}");
  fxHandle_t w = world.script("w");
  fxHandle_t g = world.script("g");
  fxHandle_t d = world.script("d");
  fxParent_t parent = World::parentAt(0, 0, 0);

  INFO(joined(world.printed));
  REQUIRE(FX_Active(w));
  REQUIRE(FX_Active(g));
  REQUIRE(FX_Active(d));

  // a way of 100 units: three quarters of it in half the time, all of it in 0.25 s
  parent.flags |= FXP_VELOCITY;
  VectorSet(parent.velocity, 100.0f, 0.0f, 0.0f);
  world.frame(w, 1000, parent);
  REQUIRE(world.entities.size() == 1);
  CHECK(world.entities[0].origin[0] == Catch::Approx(0.0f));
  world.frame(1125);
  REQUIRE(world.entities.size() == 1);
  CHECK(world.entities[0].origin[0] == Catch::Approx(75.0f));
  // and it settles 40 units over its life
  CHECK(world.entities[0].origin[2] == Catch::Approx(-5.0f));
  world.frame(1250);
  CHECK(world.entities[0].origin[0] == Catch::Approx(100.0f));
  world.frame(1500);
  CHECK(world.entities[0].origin[0] == Catch::Approx(100.0f));
  CHECK(world.entities[0].origin[2] == Catch::Approx(-20.0f));

  // the gravity is half the one of the game: 400 here is 800 u/s^2
  FX_Reset();
  parent.velocity[0] = 0.0f;
  world.frame(g, 2000, parent);
  REQUIRE(world.entities.size() == 1);
  world.frame(2500);
  REQUIRE(world.entities.size() == 1);
  CHECK(world.entities[0].origin[2] == Catch::Approx(-100.0f));

  // a drop that falls on the floor ends on it: with its stain and its light where
  // it touched, 0.125 in front of the floor as every trace ends
  FX_Reset();
  world.floorZ = 0.0f;
  parent = World::parentAt(0, 0, 50);
  world.frame(d, 3000, parent);
  int time = 3050;

  while (world.entities.size() == 1 && time < 3400)
  {
    world.frame(time);
    CHECK(world.marks == 0);
    CHECK(world.lights.empty());
    time += 50;
  }
  // from 50 units it needs 0.35 s to come down: still on its way until then
  CHECK(time == 3400);
  CHECK(world.entities.size() == 1);
  world.frame(3400);
  CHECK(world.entities.empty());
  CHECK(world.marks == 1);
  REQUIRE(world.lights.size() == 1);
  CHECK(world.lights[0].intensity == Catch::Approx(5.0f));
  CHECK(world.lights[0].r == Catch::Approx(1.0f));
  CHECK(world.lights[0].g == Catch::Approx(0.0f));
  CHECK(world.lights[0].org[2] == Catch::Approx(0.125f).margin(1e-2f));
  CHECK(fx.entityLive == 0);

  // born inside a wall: it ends there at once, and leaves nothing
  world.wallX = 0.0f;
  parent = World::parentAt(10, 0, 50);
  world.frame(d, 4000, parent);
  world.frame(4050);
  CHECK(world.entities.empty());
  CHECK(fx.entityLive == 0);
  CHECK(world.marks == 0);
  CHECK(world.lights.empty());
  CHECK(fx.warned == 0);
}

// turn <pitch> <yaw> <roll>: the particle turns from the angles it was born
// with, by the three rates, in degrees a second. Every bounce takes from the
// turn what it takes from the flight. Where the flight ends the turn ends
// too: the piece lies as it was made.
TEST_CASE("fx: a particle turns by its rates, slower after every bounce, and lies as made", "[cgame][fx]")
{
  World world("t {\nmodel box.md3\nt1 60\nt2 0\nt3 0\n"
              "emitter 10 {\nturn t1 t2 t3\nanglesModel\n}\n}"
              "b {\nmodel box.md3\nt1 60\nt2 0\nt3 0\n"
              "emitter 10 {\nturn t1 t2 t3\nmoveBounce 400 0.5\nanglesModel\n}\n}");
  fxHandle_t t = world.script("t");
  fxHandle_t b = world.script("b");

  INFO(joined(world.printed));
  REQUIRE(FX_Active(t));
  REQUIRE(FX_Active(b));

  // standing still: 60 degrees a second on the pitch
  world.frame(t, 1000, World::parentAt(0, 0, 0));
  REQUIRE(world.entities.size() == 1);
  CHECK(pitchOf(world.entities[0].axis) == Catch::Approx(0.0f).margin(1e-3f));
  world.frame(1250);
  REQUIRE(world.entities.size() == 1);
  CHECK(pitchOf(world.entities[0].axis) == Catch::Approx(15.0f).margin(0.1f));
  world.frame(1500);
  CHECK(pitchOf(world.entities[0].axis) == Catch::Approx(30.0f).margin(0.1f));

  // falling from 100 units: on the floor after half a second, at 30 degrees.
  // The bounce keeps half the speed, and half the turn: 30 degrees a second
  // on the way up and down again, which takes 0.25 s
  FX_Reset();
  world.floorZ = 0.0f;
  world.frame(b, 5000, World::parentAt(0, 0, 100));
  for (int time = 5050; time <= 5600; time += 50)
  {
    world.frame(time);
    INFO("time " << time);
    if (time == 5250)
    {
      CHECK(pitchOf(world.entities[0].axis) == Catch::Approx(15.0f).margin(0.1f));
    }
  }
  CHECK(pitchOf(world.entities[0].axis) == Catch::Approx(33.0f).margin(0.6f));

  // it goes on bouncing, ever slower and turning ever less, and lies still
  // well inside its life: as it was made, not standing on end
  world.frame(7000);
  REQUIRE(world.entities.size() == 1);
  for (int i = 0; i < 3; i++)
  {
    CHECK(world.entities[0].axis[0][i] == Catch::Approx(i == 0 ? 1.0f : 0.0f).margin(1e-4f));
    CHECK(world.entities[0].axis[1][i] == Catch::Approx(i == 1 ? 1.0f : 0.0f).margin(1e-4f));
    CHECK(world.entities[0].axis[2][i] == Catch::Approx(i == 2 ? 1.0f : 0.0f).margin(1e-4f));
  }
  CHECK(fx.warned == 0);
}

// vectorList <vector> <math> { x y z ... }: the vector the math picks from the
// list. Out of the list is the first or the last one.
TEST_CASE("fx: vectorList picks a vector by its number", "[cgame][fx]")
{
  World world("v {\nrepeat 3 {\nvectorList v0 floor(loop * 3 + 0.5) { 1 0 0  0 2 0  0 0 3 }\n"
              "size v00 + v01 + v02\nlight\n}\n}"
              "l {\nvectorList v1 5 { 1 1 1  2 2 2 }\nsize v12\nlight\n}"
              "f {\nvectorList v1 -2 { 1 1 1  2 2 2 }\nsize v10\nlight\n}"
              "e {\nvectorList v1 0 { 1 1 }\nlight\n}");
  fxHandle_t v = world.script("v");
  fxHandle_t l = world.script("l");
  fxHandle_t f = world.script("f");
  fxHandle_t e = world.script("e");
  fxParent_t origin = World::parentAt(0, 0, 0);

  INFO(joined(world.printed));
  REQUIRE(FX_Active(v));
  REQUIRE(FX_Active(l));
  REQUIRE(FX_Active(f));

  world.frame(v, 1000, origin);
  CHECK(lightSizes(world) == std::vector<float> {1.0f, 2.0f, 3.0f});

  world.begin(1100);
  FX_Run(l, &origin, nullptr);
  FX_Run(f, &origin, nullptr);
  world.end();
  CHECK(lightSizes(world) == std::vector<float> {1.0f, 2.0f});

  // two numbers are no vector: the script says so, and does not compile
  CHECK_FALSE(FX_Active(e));
  CHECK(joined(world.printed).find("three numbers for every vector") != std::string::npos);
}

// solid <number> <vector>: 1 where the point of the vector is inside something
// solid. A piece of a body that lies with its end in a wall is born there.
TEST_CASE("fx: solid tells whether a point is inside something", "[cgame][fx]")
{
  World world("s {\nsolid t0 origin\nsize t0 * 7 + 1\nlight\n}"
              "p {\ncopy parentOrigin v0\nsolid t1 v0\nsize t1 * 3 + 1\nlight\n}");
  fxHandle_t s = world.script("s");
  fxHandle_t p = world.script("p");

  INFO(joined(world.printed));
  REQUIRE(FX_Active(s));
  REQUIRE(FX_Active(p));

  world.solidBox = true;
  VectorSet(world.solidLo, 10.0f, 10.0f, 10.0f);
  VectorSet(world.solidHi, 20.0f, 20.0f, 20.0f);

  world.frame(s, 1000, World::parentAt(15, 15, 15));
  CHECK(lightSizes(world) == std::vector<float> {8.0f});
  world.frame(s, 1100, World::parentAt(21, 15, 15));
  CHECK(lightSizes(world) == std::vector<float> {1.0f});
  world.frame(s, 1200, World::parentAt(15, 15, 15));
  CHECK(lightSizes(world) == std::vector<float> {8.0f});

  world.frame(p, 1300, World::parentAt(12, 18, 11));
  CHECK(lightSizes(world) == std::vector<float> {4.0f});
  world.frame(p, 1400, World::parentAt(0, 0, 0));
  CHECK(lightSizes(world) == std::vector<float> {1.0f});
  CHECK(fx.warned == 0);
}

// bounced is how often the particle bounced before now. In the block of an
// impact it is the number of the bounce before that one: 0 in the first.
TEST_CASE("fx: bounced counts the bounces before now", "[cgame][fx]")
{
  World world("b {\nshader puff\nemitter 3 {\nmoveBounce 800 0.5\nsprite\n"
              "impact 0 {\nsize 10 + bounced * 10\ncolor 1 0 0\nlight\n}\n}\n}");
  fxHandle_t b = world.script("b");
  std::vector<float> hits;

  INFO(joined(world.printed));
  REQUIRE(FX_Active(b));

  // from 200 units it comes down on the floor at 800 u/s, and keeps half of it
  // at every bounce, until it has too little of it to rise over the hair the
  // engine leaves between a trace and what it hit: six bounces
  world.floorZ = 0.0f;
  world.frame(b, 1000, World::parentAt(0, 0, 200));
  for (int time = 1050; time <= 2500; time += 50)
  {
    world.frame(time);
    for (const World::Light& light : world.lights)
    {
      hits.push_back(light.intensity);
    }
  }
  CHECK(hits == std::vector<float> {10.0f, 20.0f, 30.0f, 40.0f, 50.0f, 60.0f});
  CHECK(fx.warned == 0);
}

// In the block of an impact the velocity is the one the particle had where it
// hit, into what it hit: what a script goes by for the size of a stain. A
// particle the first trace kills ends where it hit, with its block.
TEST_CASE("fx: an impact block sees the speed of the hit, and the first trace ends a particle where it hit", "[cgame][fx]")
{
  World world("v {\nshader puff\nemitter 1 {\nmoveBounce 800 0.4\nsprite\n"
              "impact 0 {\nsize velocity\ncolor 0 1 0\nlight\n}\n}\n}"
              "k {\nshader puff\nemitter 2 {\nimpactDeath 800\nsprite\n"
              "impact 0 {\ncolor 0 0 1\nlight\n}\n}\n}");
  fxHandle_t v = world.script("v");
  fxHandle_t k = world.script("k");
  fxParent_t parent = World::parentAt(0, 0, 50);

  INFO(joined(world.printed));
  REQUIRE(FX_Active(v));
  REQUIRE(FX_Active(k));

  // thrown down at 300 u/s from 50 units: it meets the floor after 0.125 s at
  // 300 + 800 * 0.125 u/s, and that is what the block is given
  world.floorZ = 0.0f;
  parent.flags |= FXP_VELOCITY;
  VectorSet(parent.velocity, 0.0f, 0.0f, -300.0f);
  world.frame(v, 1000, parent);
  world.frame(1050);
  world.frame(1100);
  CHECK(world.lights.empty());
  world.frame(1150);
  REQUIRE(world.lights.size() == 1);
  CHECK(world.lights[0].intensity == Catch::Approx(499.6f).epsilon(2e-3f));
  CHECK(world.lights[0].g == Catch::Approx(1.0f));

  // the first trace ends it: where it hit, after 0.25 s from 50 units, with
  // its block there and nothing more
  FX_Reset();
  parent = World::parentAt(0, 0, 50);
  world.frame(k, 2000, parent);
  world.frame(2100);
  CHECK(world.lights.empty());
  world.frame(2250);
  CHECK(world.entities.empty());
  CHECK(fx.entityLive == 0);
  REQUIRE(world.lights.size() == 1);
  CHECK(world.lights[0].b == Catch::Approx(1.0f));
  CHECK(world.lights[0].org[2] == Catch::Approx(0.125f).margin(1e-2f));
  CHECK(fx.warned == 0);
}

// What the parent says of a body torn apart, in the math and as vectors.
TEST_CASE("fx: the parent tells of a blast, a frozen body, a weapon and how the body stood", "[cgame][fx]")
{
  World world("w {\nsize parentblast * 2 + parentfrozen * 100 + parentweapon + parentheight / 10"
              " + parentlying + parentblast2 * 3\ncopy parentBlast v0\nlight\nsize v01\nlight\n}"
              "s {\npushParent blast\npop v1\nsize v10 * 10 + v11\nlight\n}");
  fxHandle_t w = world.script("w");
  fxHandle_t s = world.script("s");
  fxParent_t parent = World::parentAt(0, 0, 0);

  INFO(joined(world.printed));
  REQUIRE(FX_Active(w));
  REQUIRE(FX_Active(s));

  // the blast is 5 long, the body frozen, hit with the rail, standing, on its back
  parent.flags |= FXP_BLAST | FXP_FROZEN | FXP_WEAPON | FXP_STANCE;
  VectorSet(parent.blast, 3.0f, 4.0f, 0.0f);
  parent.frozen = 1.0f;
  parent.weapon = 7.0f;
  parent.height = 56.0f;
  parent.lying = -1.0f;

  world.begin(1000);
  FX_Run(w, &parent, nullptr);
  FX_Run(s, &parent, nullptr);
  world.end();
  CHECK(lightSizes(world) == std::vector<float> {4.0f, 34.0f, 121.6f});

  // without a blast, not frozen, crouched: nothing of the blast is in it
  parent.frozen = 0.0f;
  parent.height = 24.0f;
  parent.lying = 0.0f;
  VectorClear(parent.blast);
  world.begin(1100);
  FX_Run(w, &parent, nullptr);
  world.end();
  CHECK(lightSizes(world) == std::vector<float> {0.0f, 9.4f});
  CHECK(fx.warned == 0);
}

// What a script is given for a body torn apart: where it is, how fast it was
// going, what tore it, where it faced and how it stood, whether it was frozen,
// and the color of its blood. The same facts the pieces of the cgame go by
// (GibsBurst). Without a script, or with gibs or blood off, there is nothing
// for a script to do.
TEST_CASE("fx: the gibbing hands the script the body, and nothing without a script", "[cgame][fx]")
{
  const char* script = "player/gibbed {\n"
                       "size parentvelocity * 0.01 + parentblast * 0.001 + parentfrozen * 3 + parentweapon * 0.1"
                       " + parentheight * 0.001 + parentlying * 0.01 + parentblast1 * 0.001\n"
                       "copy parentDir v0\n"
                       "copy parentBlast v1\n"
                       "light\n"
                       "size red * 100 + green * 10 + blue + v00 * 0.1 + v01 * 0.1 + v12 * 0.1 + parentyaw * 0.001\n"
                       "light\n"
                       "}";
  World world("", script);
  entityState_t body {};
  int key = 0;
  int time;

  INFO(joined(world.printed));
  REQUIRE(FX_Active(fxCommon.gibbed));

  // a player looking along y, pushed by the server, torn apart by a rocket that
  // flew along x: its hit is in the snapshot of the gibbing
  body.number = 5;
  body.eType = ET_PLAYER;
  body.legsAnim = LEGS_IDLE;
  VectorSet(body.apos.trBase, 0.0f, 90.0f, 0.0f);
  VectorSet(body.pos.trDelta, 10.0f, 20.0f, 30.0f);
  CG_GibsBodiesLeaving(&world.snapshot);
  {
    entityState_t& rocket = world.snapshot.entities[world.snapshot.numEntities++];

    rocket.eType = ET_GENERAL;
    rocket.event = EV_MISSILE_HIT;
    rocket.weapon = WP_ROCKET_LAUNCHER;
    rocket.otherEntityNum = 5;
    rocket.pos.trType = TR_LINEAR;
    VectorSet(rocket.pos.trDelta, 200.0f, 0.0f, 0.0f);
  }

  // standing: 56 tall, not lying. The speed is 37.4, the blast 500 along x.
  // The body faced y. The blood is red
  world.begin(1000);
  CHECK(FX_Gibbed(vec3_t {10.0f, 20.0f, 30.0f}, &body, qfalse, &key));
  world.end();
  REQUIRE(world.lights.size() == 2);
  CHECK(world.lights[0].intensity == Catch::Approx(0.3742f + 0.5f + 0.056f).margin(2e-3f));
  CHECK(world.lights[1].intensity == Catch::Approx(100.19f).margin(2e-3f));
  CHECK(fx.entityLive == 0);

  // crouched: 24 tall
  world.begin(1100);
  body.legsAnim = LEGS_IDLECR;
  CHECK(FX_Gibbed(vec3_origin, &body, qfalse, &key));
  world.end();
  CHECK(world.lights[0].intensity == Catch::Approx(0.3742f + 0.5f + 0.024f).margin(2e-3f));

  // a corpse on its back: -1. One on its face: 1
  world.begin(1200);
  body.legsAnim = BOTH_DEATH1;
  CHECK(FX_Gibbed(vec3_origin, &body, qfalse, &key));
  world.end();
  CHECK(world.lights[0].intensity == Catch::Approx(0.3742f + 0.5f + 0.056f - 0.01f).margin(2e-3f));
  world.begin(1300);
  body.legsAnim = BOTH_DEAD2;
  CHECK(FX_Gibbed(vec3_origin, &body, qfalse, &key));
  world.end();
  CHECK(world.lights[0].intensity == Catch::Approx(0.3742f + 0.5f + 0.056f + 0.01f).margin(2e-3f));

  // frozen: so it says. And black blood, and the old white
  world.begin(1400);
  CHECK(FX_Gibbed(vec3_origin, &body, qtrue, &key));
  world.end();
  CHECK(world.lights[0].intensity == Catch::Approx(0.3742f + 0.5f + 0.056f + 0.01f + 3.0f).margin(2e-3f));
  cg_blackBlood.integer = 1;
  world.begin(1500);
  CHECK(FX_Gibbed(vec3_origin, &body, qfalse, &key));
  world.end();
  CHECK(world.lights[1].intensity == Catch::Approx(0.19f).margin(2e-3f));
  cg_blackBlood.integer = 0;
  cg_oldBlood.integer = 1;
  world.begin(1600);
  CHECK(FX_Gibbed(vec3_origin, &body, qfalse, &key));
  world.end();
  CHECK(world.lights[1].intensity == Catch::Approx(111.19f).margin(2e-3f));
  cg_oldBlood.integer = 0;

  // with gibs off, then with blood off: the script is not run, and the caller
  // goes on to its own, which makes nothing either. And not without a snapshot
  time = 1700;
  for (const int off : {0, 1})
  {
    cg_gibs.integer = off;
    com_blood.integer = 1 - off;
    world.begin(time);
    CHECK_FALSE(FX_Gibbed(vec3_origin, &body, qfalse, &key));
    world.end();
    CHECK(world.lights.empty());
    time += 100;
  }
  cg_gibs.integer = 1;
  com_blood.integer = 1;
  cg.snap = nullptr;
  world.begin(time);
  CHECK_FALSE(FX_Gibbed(vec3_origin, &body, qfalse, &key));
  world.end();
  cg.snap = &world.snapshot;

  // and without the script there is nothing to run
  World none("", "");
  entityState_t same {};

  world.begin(time + 100);
  CHECK_FALSE(FX_Gibbed(vec3_origin, &same, qfalse, &key));
  world.end();
  CHECK(world.lights.empty());
  CHECK(fx.warned == 0);
}

// What the drops of a hit are handed: where the wound is, the weapon, the
// color of the blood. What a rail hands: where the blood comes out and along
// which way.
TEST_CASE("fx: a hit and a rail hand the scripts the wound, the weapon and the blood", "[cgame][fx]")
{
  World world("", "player/hitDrops {\nsize parentweapon\nlight\n}"
                  "player/railBlood {\nsize dir2 * 10 + parentorigin0\ncolor 0 1 0\nlight\n}");

  INFO(joined(world.printed));
  REQUIRE(FX_Active(fxCommon.hitDrops));
  REQUIRE(FX_Active(fxCommon.railBlood));

  world.begin(1000);
  FX_HitDrops(vec3_t {10.0f, 20.0f, 30.0f}, WP_PLASMAGUN);
  world.end();
  REQUIRE(world.lights.size() == 1);
  CHECK(world.lights[0].intensity == Catch::Approx(static_cast<float>(WP_PLASMAGUN)));
  CHECK(world.lights[0].org[0] == Catch::Approx(10.0f));
  CHECK(world.lights[0].org[1] == Catch::Approx(20.0f));
  CHECK(world.lights[0].org[2] == Catch::Approx(30.0f));
  CHECK(world.lights[0].r == Catch::Approx(1.0f));
  CHECK(world.lights[0].g == Catch::Approx(0.0f));
  CHECK(world.lights[0].b == Catch::Approx(0.0f));

  // the blood of the hit is black with cg_blackBlood
  cg_blackBlood.integer = 1;
  world.begin(1100);
  FX_HitDrops(vec3_t {10.0f, 20.0f, 30.0f}, WP_MACHINEGUN);
  world.end();
  CHECK(world.lights[0].intensity == Catch::Approx(static_cast<float>(WP_MACHINEGUN)));
  CHECK(world.lights[0].r == Catch::Approx(0.0f));
  cg_blackBlood.integer = 0;

  // the rail: out of the far side of the body, straight down the beam
  world.begin(1200);
  FX_GibsRailBlood(vec3_t {100.0f, 0.0f, 40.0f}, vec3_t {0.0f, 0.0f, -1.0f});
  world.end();
  REQUIRE(world.lights.size() == 1);
  CHECK(world.lights[0].intensity == Catch::Approx(90.0f));
  CHECK(world.lights[0].org[0] == Catch::Approx(100.0f));
  CHECK(world.lights[0].g == Catch::Approx(1.0f));

  // without the scripts the hooks make nothing
  World none("", "");

  world.begin(1300);
  FX_HitDrops(vec3_origin, WP_PLASMAGUN);
  FX_GibsRailBlood(vec3_origin, vec3_t {0.0f, 0.0f, 1.0f});
  world.end();
  CHECK(world.lights.empty());
  CHECK(fx.entityLive == 0);
  CHECK(fx.warned == 0);
}

// A blast throws the pieces a script marked as a piece of a body (gib), by the
// rule the cgame throws its own by: away from the blast and up, at 500 u/s by
// the size of the piece, weaker to the edge of the reach. Left alone: what is
// no piece, what was just born, what is out of reach and what is behind a wall.
// What it throws lives on for four seconds at least, and turns again.
TEST_CASE("fx: a blast throws the pieces of a body that a script made", "[cgame][fx]")
{
  World world("p {\nshader puff\nt0 1.2\nemitter 30 {\nmoveBounce 400 0.5\ngib t0\nsprite\n}\n}"
              "n {\nshader puff\nemitter 30 {\nmoveBounce 400 0.5\nsprite\n}\n}"
              "t {\nshader puff\nt1 velocity * 0.7\nt2 0\nt3 0\nt0 1\nemitter 30 {\nturn t1 t2 t3\ngib t0\nsprite\n}\n}"
              "s {\nshader puff\nt0 1\nemitter 0.6 {\ngib t0\nsprite\n}\n}");
  fxHandle_t p = world.script("p");
  fxHandle_t n = world.script("n");
  fxHandle_t t = world.script("t");
  fxHandle_t s = world.script("s");
  fxParent_t piece = World::parentAt(0, 0, 100);
  const vec3_t blast = {0.0f, 0.0f, 0.0f};
  const vec3_t from = {0.0f, 0.0f, 2.0f};
  const float radius = 120.0f;
  const float places[5][2] = {{0, 0}, {50, 0}, {100, 0}, {0, 200}, {0, 50}};

  INFO(joined(world.printed));
  REQUIRE(FX_Active(p));
  REQUIRE(FX_Active(n));
  REQUIRE(FX_Active(t));
  REQUIRE(FX_Active(s));

  // a floor, and a wall at x = 60
  world.floorZ = 0.0f;
  world.wallX = 60.0f;

  // pieces at the heart of the blast, halfway to the edge of its reach, behind
  // the wall, and out of reach; what is no piece; and one that turns by its speed
  world.begin(1000);
  piece.origin[0] = 0.0f;
  piece.origin[1] = 0.0f;
  FX_Run(p, &piece, nullptr);
  piece.origin[0] = 50.0f;
  FX_Run(p, &piece, nullptr);
  piece.origin[0] = 100.0f;
  FX_Run(p, &piece, nullptr);
  piece.origin[0] = 0.0f;
  piece.origin[1] = 200.0f;
  FX_Run(p, &piece, nullptr);
  piece.origin[1] = 50.0f;
  FX_Run(n, &piece, nullptr);
  piece.flags |= FXP_VELOCITY;
  VectorSet(piece.velocity, 100.0f, 0.0f, 0.0f);
  piece.origin[1] = 60.0f;
  piece.origin[2] = 40.0f;
  FX_Run(t, &piece, nullptr);
  world.end();

  // two seconds on the five that fell lie still on the floor
  for (int time = 1050; time <= 3000; time += 50)
  {
    world.frame(time);
  }
  REQUIRE(fx.last.entityCount == 6);
  for (int i = 0; i < 5; i++)
  {
    fxEntity_t* lying = particleAt(places[i][0], places[i][1]);

    INFO("piece " << i);
    REQUIRE(lying);
    CHECK(lying->flags & FX_ENT_STATIONARY);
    CHECK(lying->velocity[2] == 0.0f);
    CHECK(lying->bounces > 0);
    CHECK(lying->origin[2] == Catch::Approx(0.125f).margin(1e-2f));
  }

  // the blast, where a frame builds its scene: between what lives already and
  // what the end of the frame runs
  world.begin(3000);
  FX_GibsKick(blast, from, radius);
  world.end();

  // at the heart of the blast: straight up, at 500 by 1.2
  fxEntity_t* heart = particleAt(0, 0);
  fxEntity_t* edge = particleAt(50, 0);

  REQUIRE(heart);
  CHECK_FALSE(heart->flags & FX_ENT_STATIONARY);
  CHECK(heart->velocity[0] == Catch::Approx(0.0f).margin(1e-3f));
  CHECK(heart->velocity[1] == Catch::Approx(0.0f).margin(1e-3f));
  CHECK(heart->velocity[2] == Catch::Approx(599.4f).margin(0.1f));
  // off the floor again: it counts its bounces from the start, and bleeds from
  // its next landing on
  CHECK(heart->bounces == 0);

  // halfway to the edge: 500 by (1 - 50 / 120) by 1.2, away from the blast and up
  REQUIRE(edge);
  CHECK_FALSE(edge->flags & FX_ENT_STATIONARY);
  CHECK(edge->velocity[0] == Catch::Approx(312.8f).margin(0.5f));
  CHECK(edge->velocity[1] == Catch::Approx(0.0f).margin(1e-3f));
  CHECK(edge->velocity[2] == Catch::Approx(157.3f).margin(0.5f));
  CHECK(edge->bounces == 0);

  // behind the wall, out of reach, and what is no piece: left lying
  fxEntity_t* behind = particleAt(100, 0);
  fxEntity_t* away = particleAt(0, 200);
  fxEntity_t* none = particleAt(0, 50);

  REQUIRE(behind);
  REQUIRE(away);
  REQUIRE(none);
  CHECK(behind->flags & FX_ENT_STATIONARY);
  CHECK(away->flags & FX_ENT_STATIONARY);
  CHECK(none->flags & FX_ENT_STATIONARY);
  CHECK(behind->bounces > 0);

  // the piece that turns: 0.7 degrees a second for every u/s it goes. It stood
  // still, at 100 u/s; now it goes 500 by (1 - 72 / 120), and turns by that
  fxEntity_t* turning = particleAt(0, 60);

  REQUIRE(turning);
  CHECK(turning->velocity[0] == Catch::Approx(0.0f).margin(1e-3f));
  CHECK(turning->velocity[1] == Catch::Approx(123.6f).margin(0.5f));
  CHECK(turning->velocity[2] == Catch::Approx(156.7f).margin(0.5f));
  CHECK(turning->turn[0] == Catch::Approx(139.7f).margin(0.5f));

  // and on they fly: the one at the heart is 30 up after the next frame. It
  // lay 0.125 over the blast, so it got 500 by (1 - 0.125 / 120) by 1.2
  world.begin(3050);
  CHECK(heart->lastOrigin[2] == Catch::Approx(29.0f).margin(0.5f));
  world.end();

  // what was born in the last 100 ms is the burst of the blast itself: left
  // alone. A piece near the end of its life is not to go away while it flies
  FX_Reset();
  world.begin(5000);
  piece = World::parentAt(0, 0, 50);
  FX_Run(s, &piece, nullptr);
  world.end();
  world.begin(5050);
  piece = World::parentAt(0, 60, 50);
  FX_Run(s, &piece, nullptr);
  world.end();
  world.begin(5100);
  FX_GibsKick(blast, from, radius);
  world.end();
  REQUIRE(particleAt(0, 0));
  REQUIRE(particleAt(0, 60));
  CHECK(particleAt(0, 0)->velocity[2] == Catch::Approx(291.7f).margin(0.5f));
  // the younger one, 50 ms old, is left alone
  CHECK(particleAt(0, 60)->velocity[2] == Catch::Approx(0.0f));

  // and thrown from the next frame on, 100 ms after it was born
  world.begin(5150);
  FX_GibsKick(blast, from, radius);
  world.end();
  CHECK(particleAt(0, 60)->velocity[1] == Catch::Approx(97.6f).margin(0.5f));
  CHECK(particleAt(0, 60)->velocity[2] == Catch::Approx(144.9f).margin(0.5f));

  // the one born at 5000 was to end at 5600: thrown at 5100, it flies on for
  // four seconds at least
  world.frame(9050);
  CHECK(fx.last.entityCount == 2);
  CHECK(fx.warned == 0);
}

// A script may call one that the file has after it. The callee is compiled
// from inside the caller's compile, and its code goes after the caller's own,
// whole: it was written over the beginning of the caller's, which then ran
// nonsense.
TEST_CASE("fx: a script can call one that the file has after it", "[cgame][fx]")
{
  World world("", "a {\nrepeat 3 {\nscript b\n}\n}\n"
                  "b {\nemitter 1 {\nsize 2\nlight\n}\n}\n"
                  "c {\nscript a\nscript b\n}\n"
                  "d {\nif 1 {\nscript c\n}\n}\n"
                  "e {\nscript f\n}\nf {\nscript g\n}\ng {\nscript h\n}\nh {\nlight\n}\n");
  const struct
  {
    const char* name;
    int lights;
  } scripts[] = {
    {"a", 3}, {"b", 1}, {"c", 4}, {"d", 4}, {"e", 1}, {"f", 1}, {"g", 1}, {"h", 1},
  };
  const fxParent_t origin = World::parentAt(0, 0, 0);
  int time = 1000;

  INFO(joined(world.printed));
  for (const auto& item : scripts)
  {
    fxHandle_t handle = world.script(item.name);

    INFO(item.name);
    REQUIRE(FX_Active(handle));
    FX_Reset();
    world.begin(time);
    FX_Run(handle, &origin, nullptr);
    world.end();
    CHECK(world.lights.size() == static_cast<size_t>(item.lights));
    time += 100;
  }
  CHECK(fx.warned == 0);
}




// What the spot of a hit is handed: where it is, the way out of the body
// there, the weapon, whether the body was frozen, which blood the player asks
// for and its color, and whether it is the body of the one who looks. With the
// alternative blood the color is its own; a frozen body brings no blood color.
// Without the script the hook leaves the spot to the cgame.
TEST_CASE("fx: the spot of a hit hands the script the hit, the frozen body and the blood asked for", "[cgame][fx]")
{
  World world("", "player/hitBlood {\n"
                  "size parentsize * 100 + parentfrozen * 10 + parentweapon + parentwidth * 7\n"
                  "copy parentDir v0\n"
                  "light\n"
                  "size red * 100 + green * 10 + blue + v00 * 0.1 + v01 * 0.1 + v02 * 0.1\n"
                  "light\n"
                  "}");
  const vec3_t point = {10.0f, 20.0f, 30.0f};
  const vec3_t dir = {0.0f, 0.0f, 1.0f};
  vec4_t savedAlt;

  INFO(joined(world.printed));
  REQUIRE(FX_Active(fxCommon.hitBlood));
  Vector4Copy(cg.beAltBloodColor, savedAlt);

  // the mod's blood, red, on the body of another: plasma is weapon 8
  world.begin(1000);
  CHECK(FX_HitBlood(point, dir, WP_PLASMAGUN, 3, qfalse, 0));
  world.end();
  REQUIRE(world.lights.size() == 2);
  CHECK(world.lights[0].org[0] == Catch::Approx(10.0f));
  CHECK(world.lights[0].org[2] == Catch::Approx(30.0f));
  CHECK(world.lights[0].intensity == Catch::Approx(8.0f));
  CHECK(world.lights[1].intensity == Catch::Approx(100.1f));

  // the old blood: number 1; without picmip: 2; black blood is black
  cg_blackBlood.integer = 1;
  world.begin(1100);
  CHECK(FX_HitBlood(point, dir, WP_MACHINEGUN, 3, qfalse, 1));
  world.end();
  CHECK(world.lights[0].intensity == Catch::Approx(100.0f + 2.0f));
  CHECK(world.lights[1].intensity == Catch::Approx(0.1f));
  cg_blackBlood.integer = 0;

  // the alternative blood: number 3, in a color of its own
  VectorSet(cg.beAltBloodColor, 0.25f, 0.5f, 0.75f);
  cg.beAltBloodColor[3] = 1.0f;
  world.begin(1200);
  CHECK(FX_HitBlood(point, dir, WP_ROCKET_LAUNCHER, 3, qfalse, 3));
  world.end();
  CHECK(world.lights[0].intensity == Catch::Approx(300.0f + 5.0f));
  CHECK(world.lights[1].intensity == Catch::Approx(25.0f + 5.0f + 0.75f + 0.1f));
  Vector4Copy(savedAlt, cg.beAltBloodColor);

  // the body of the one who looks is said by width; a frozen body by frozen,
  // and it brings no blood color: white is what a script starts with
  cg.snap->ps.clientNum = 3;
  world.begin(1300);
  CHECK(FX_HitBlood(point, dir, WP_ROCKET_LAUNCHER, 3, qtrue, 0));
  world.end();
  CHECK(world.lights[0].intensity == Catch::Approx(10.0f + 5.0f + 7.0f));
  CHECK(world.lights[1].intensity == Catch::Approx(111.1f));
  cg.snap->ps.clientNum = 0;

  // without the script the cgame draws the spot itself
  World none("", "");

  none.begin(1400);
  CHECK_FALSE(FX_HitBlood(point, dir, WP_ROCKET_LAUNCHER, 3, qfalse, 0));
  CHECK_FALSE(FX_HitBlood(point, dir, WP_ROCKET_LAUNCHER, 3, qtrue, 0));
  none.end();
  CHECK(none.lights.empty());
  CHECK(fx.warned == 0);
}

// The color a frozen body is drawn in is handed to the gibbing: the one the
// cgame resolved for that player, by the settings for his team or for enemies.
// A body that is not frozen brings the color of its blood.
TEST_CASE("fx: a frozen body is torn apart in the color it is drawn in as frozen", "[cgame][fx]")
{
  World world("", "player/gibbed {\nsize red * 100 + green * 10 + blue\nlight\n}");
  entityState_t body = standing(vec3_t {100.0f, 0.0f, 50.0f});
  vec3_t savedFrozen {};
  int key = 0;

  INFO(joined(world.printed));
  REQUIRE(FX_Active(fxCommon.gibbed));
  VectorCopy(cgs.clientinfo[5].colors.frozen, savedFrozen);
  VectorSet(cgs.clientinfo[5].colors.frozen, 0.2f, 0.4f, 0.8f);
  body.clientNum = 5;

  world.begin(1000);
  CHECK(FX_Gibbed(vec3_origin, &body, qtrue, &key));
  world.end();
  REQUIRE(world.lights.size() == 1);
  CHECK(world.lights[0].intensity == Catch::Approx(24.8f));

  // thawed: the blood, red
  world.begin(1100);
  CHECK(FX_Gibbed(vec3_origin, &body, qfalse, &key));
  world.end();
  CHECK(world.lights[0].intensity == Catch::Approx(100.0f));
  VectorCopy(savedFrozen, cgs.clientinfo[5].colors.frozen);
  CHECK(fx.warned == 0);
}

// A hit on a body goes through the cgame, which asks the scripts: the spot on
// the skin is player/hitBlood, what drips is player/hitDrops. A frozen body is
// ice: no spot of blood, no drops, and no stream from a rail; the script of
// the spot is asked all the same, with the body known as frozen, and has the
// electric hit there. A thawed body gets the spot of the cgame, a sprite of
// the blood the player asks for, in the color and at the width of it. Without
// scripts the cgame draws its own spot, and on ice nothing.
TEST_CASE("fx: a hit asks the scripts for the spot and the drops, and a frozen body bleeds not", "[cgame][fx]")
{
  const std::string player = assetFile("fx_player.fx");
  vec3_t point = {0.0f, 0.0f, 40.0f};
  vec3_t from = {-200.0f, 0.0f, 34.0f};
  vec3_t to = {200.0f, 0.0f, 34.0f};
  const vec3_t dir = {0.0f, 0.0f, 1.0f};
  const int savedFreeze = cgs.osp.gameTypeFreeze;
  const int savedOldBlood = cg_oldBlood.integer;
  const int savedNomip = cg_nomip.integer;
  const int savedAlt = cg_altBlood.integer;
  const int savedFeatures = cgs.beFeaturesEnabled;
  const int savedClient = cg.snap->ps.clientNum;
  centity_t savedBody;

  REQUIRE_FALSE(player.empty());
  World world("", player);
  const int sphere = world.handle("models/gibs/sphere.md3");
  const int spots[] = {
    world.handle("beBloodExplosion"), world.handle("bloodExplosion"),
    world.handle("beBloodExplosionNoPicMip"), world.handle("bloodExplosionNew"),
  };

  INFO(joined(world.printed));
  REQUIRE(FX_Active(fxCommon.hitBlood));
  REQUIRE(FX_Active(fxCommon.hitDrops));
  REQUIRE(FX_Active(fxCommon.railBlood));
  CG_InitLocalEntities();
  savedBody = cg_entities[5];
  // the player 5 is a frozen body standing at (0, 0, 24): battlesuit and no
  // weapon, as the cgame knows one
  cgs.osp.gameTypeFreeze = 1;
  VectorSet(cg_entities[5].lerpOrigin, 0.0f, 0.0f, 24.0f);
  cg_entities[5].currentValid = qtrue;
  cg_entities[5].currentState.eType = ET_PLAYER;
  cg_entities[5].currentState.clientNum = 5;
  cg_entities[5].currentState.powerups = 1 << PW_BATTLESUIT;
  cg_entities[5].currentState.weapon = WP_NONE;
  cg_entities[5].currentState.legsAnim = LEGS_IDLE;
  world.cvars["cg_newGibs"] = "1";

  // frozen: the hit crackles, and no blood is anywhere, neither of the
  // scripts nor of the cgame
  world.begin(1000);
  CG_Bleed(point, dir, 5, WP_ROCKET_LAUNCHER);
  world.end();
  CHECK(countModels(world) == 1);
  for (const refEntity_t& ent : world.entities)
  {
    if (ent.reType == RT_MODEL)
    {
      CHECK(ent.hModel == sphere);
    }
    else
    {
      for (int spot : spots)
      {
        CHECK(ent.customShader != spot);
      }
    }
  }
  CHECK(cg_activeLocalEntities.next == &cg_activeLocalEntities);
  const int crackling = fx.entityLive;

  world.begin(1100);
  CG_GibsHitBlood(point, 5, WP_ROCKET_LAUNCHER);
  world.end();
  CHECK(fx.entityLive == crackling);

  // a rail through the frozen body: the hit where the beam went in crackles, once, and nothing comes out of the far side
  FX_Reset();
  world.begin(2000);
  CG_GibsRailHit(from, to, 5);
  world.end();
  // a flash, a ball, eight sparks
  CHECK(fx.entityLive == 10);
  CHECK(world.marks == 0);
  CHECK(cg_activeLocalEntities.next == &cg_activeLocalEntities);

  // thawed: the spot is the blood the player asks for, the mod's own, 14 wide
  // for half a second, and the drops fall
  cg_entities[5].currentState.weapon = WP_ROCKET_LAUNCHER;
  FX_Reset();
  world.begin(3000);
  CG_Bleed(point, dir, 5, WP_ROCKET_LAUNCHER);
  world.end();
  REQUIRE(countSprites(world, -1) == 1);
  CHECK(world.entities[0].customShader == spots[0]);
  CHECK(world.entities[0].radius == Catch::Approx(14.0f));
  CHECK(world.entities[0].shaderRGBA[0] == 255);
  CHECK(world.entities[0].shaderRGBA[1] == 0);
  CHECK(world.entities[0].renderfx == RF_NOSHADOW);
  world.begin(3100);
  CG_GibsHitBlood(point, 5, WP_ROCKET_LAUNCHER);
  world.end();
  CHECK(fx.entityLive == 7);

  // the rail through a thawed body: the spot where it went in, and the stream
  FX_Reset();
  world.begin(4000);
  CG_GibsRailHit(from, to, 5);
  world.end();
  CHECK(fx.entityLive == 27);
  CHECK(world.entities[0].customShader == spots[0]);

  // by the settings of the player: the old blood, the mod's without picmip,
  // and the alternative one, larger and in its own color
  FX_Reset();
  cg_oldBlood.integer = 1;
  world.begin(5000);
  CG_Bleed(point, dir, 5, WP_ROCKET_LAUNCHER);
  world.end();
  CHECK(world.entities[0].customShader == spots[1]);
  CHECK(world.entities[0].radius == Catch::Approx(14.0f));
  cg_oldBlood.integer = 0;
  cg_nomip.integer |= 0x80;
  world.begin(5100);
  CG_Bleed(point, dir, 5, WP_ROCKET_LAUNCHER);
  world.end();
  CHECK(world.entities[0].customShader == spots[2]);
  cg_nomip.integer = savedNomip;
  cgs.beFeaturesEnabled |= CG_BE_ALT_BLOOD;
  cg_altBlood.integer = 1;
  VectorSet(cg.beAltBloodColor, 0.25f, 0.5f, 0.75f);
  cg.beAltBloodColor[3] = 1.0f;
  world.begin(5200);
  CG_Bleed(point, dir, 5, WP_ROCKET_LAUNCHER);
  world.end();
  CHECK(world.entities[0].customShader == spots[3]);
  CHECK(world.entities[0].radius == Catch::Approx(24.0f));
  CHECK(world.entities[0].shaderRGBA[0] == 63);
  CHECK(world.entities[0].shaderRGBA[1] == 127);
  CHECK(world.entities[0].shaderRGBA[2] == 191);
  cg_altBlood.integer = savedAlt;

  // on the body of the one who looks the spot is for the third person only,
  // so that it does not hang all over the view
  cg.snap->ps.clientNum = 5;
  world.begin(5300);
  CG_Bleed(point, dir, 5, WP_ROCKET_LAUNCHER);
  world.end();
  CHECK((world.entities[0].renderfx & RF_THIRD_PERSON) != 0);
  cg.snap->ps.clientNum = savedClient;

  // without the scripts the cgame draws its own spot, and on ice nothing
  World none("", "");
  centity_t savedThere = cg_entities[6];

  CG_InitLocalEntities();
  cg_entities[6].currentValid = qtrue;
  cg_entities[6].currentState.eType = ET_PLAYER;
  cg_entities[6].currentState.powerups = 1 << PW_BATTLESUIT;
  cg_entities[6].currentState.weapon = WP_NONE;
  none.begin(6000);
  CG_Bleed(point, dir, 6, WP_ROCKET_LAUNCHER);
  CG_GibsHitBlood(point, 6, WP_ROCKET_LAUNCHER);
  none.end();
  CHECK(cg_activeLocalEntities.next == &cg_activeLocalEntities);
  CHECK(fx.entityLive == 0);

  cg_entities[6].currentState.weapon = WP_ROCKET_LAUNCHER;
  none.begin(6100);
  CG_Bleed(point, dir, 6, WP_ROCKET_LAUNCHER);
  none.end();
  REQUIRE(cg_activeLocalEntities.next != &cg_activeLocalEntities);
  CHECK(cg_activeLocalEntities.next->leType == LE_EXPLOSION);
  CHECK(cg_activeLocalEntities.next->refEntity.radius == Catch::Approx(14.0f));
  CG_InitLocalEntities();
  cg_entities[6] = savedThere;

  // what was there before
  cgs.osp.gameTypeFreeze = savedFreeze;
  cgs.beFeaturesEnabled = savedFeatures;
  cg_oldBlood.integer = savedOldBlood;
  cg_nomip.integer = savedNomip;
  cg_entities[5] = savedBody;
  CHECK(fx.warned == 0);
}




static void step(const char* msg)
{
  std::printf("  %s\n", msg);
  std::fflush(stdout);
}

static void stepn(const char* msg, int a, int b)
{
  std::printf("  %s %d %d\n", msg, a, b);
  std::fflush(stdout);
}

