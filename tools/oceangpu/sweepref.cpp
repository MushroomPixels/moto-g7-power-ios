// SPDX-License-Identifier: MIT
//
// sweepref: one test of the CoreAnimation shader sweep (tools/oceangpu/gen-sweep.py).
//
//   sweepref CACHE SCENE OUT.rec [--mesa]
//
// The generalisation of airref.cpp (M7) to any vertex/fragment pair of the AOT
// shader cache:
//  1. CPU reference: the SCENE's two AIR modules (unmodified apart from removed
//     fast-math flags and the host triple) are JIT-compiled with LLVM ORC and run
//     for every vertex and every 2x2 pixel quad that touches the triangle; the
//     air.* intrinsics get bodies here (texture sampling, derivatives and texture
//     queries call C helpers). Derivatives: a quad is re-run until the values
//     every dfdx/dfdy/fwidth call sees in all four lanes are stable, then the
//     derivative is the lane difference (coarse, as ir3's dsx/dsy; pixels whose
//     result changes with fine derivatives are "don't care").
//  2. GPU stream: tools/metalsh/ocean_a5xx_emit.c through sweep-emit.c, from the
//     cache entries of the same functions, with the same inputs.
//  3. OUT.rec: one test record of the sweep file (format in docs/metal-shader-sweep.md,
//     reader tools/oceangpu/ogpu-sweep.c): buffer image, relocations, render-target
//     init pattern, expected RGBA8 images and a per-pixel mask
//     (0 untouched, 1 covered, 2 don't care).
//
// Pixels are "don't care" when their centre lies within 1/64 px of an edge, when a
// nearest-filtered sample lies within 1/64 texel of a texel boundary (not exactly on it), when an
// output is NaN, when the derivative mode matters, or when one ulp on a division or
// transcendental result or on an interpolated varying moves the result by more than the
// tolerance (precision runs; SWEEPREF_NO_PERTURB turns them off). Exit status: 0 written,
// 3 skipped (the reason on stdout as "skip: ..."), 1 error.
//
// Root-causing phone mismatches: SWEEPREF_EMU=a,b=v,... emulates suspected hardware
// behaviour (s16wrap, hexp2m=N, hlog2m=N, nearbias=D, linbias=D, linq=B, subtex=B,
// unnorm_ignored, cwrap=M, cfilt=F, fbq=B, rcpdiv, sizelod, f16rtz, varulp=U; see emu()/emuv() uses),
// SWEEPREF_PIX="x,y;..." prints the computed values of those pixels, SWEEPREF_TRACE=x,y the
// samples and interpolated inputs of one pixel, SWEEPREF_DUMPIN the inputs of every lane (for
// tools/oceangpu/ir3emu.py, which runs the compiled ir3 code on them). Records written with
// SWEEPREF_EMU are not valid tests.
#include <llvm/ADT/APFloat.h>
#include <llvm/ExecutionEngine/Orc/ExecutionUtils.h>
#include <llvm/ExecutionEngine/Orc/LLJIT.h>
#include <llvm/ExecutionEngine/Orc/ThreadSafeModule.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Metadata.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/IRReader/IRReader.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "sweep-emit.h"

using namespace llvm;

[[noreturn]] static void
die(const std::string &m)
{
   fprintf(stderr, "sweepref: %s\n", m.c_str());
   exit(1);
}

[[noreturn]] static void
skip(const std::string &m)
{
   printf("skip: %s\n", m.c_str());
   exit(3);
}

// ---------------------------------------------------------------- shared with ogpu-sweep.c
static uint32_t
pattern(uint32_t i, uint32_t seed)
{
   uint32_t h = i * 0x9e3779b1u + seed * 0x85ebca77u;
   h ^= h >> 15;
   h *= 0x2c1b3c6du;
   h ^= h >> 12;
   h *= 0x297a2d39u;
   h ^= h >> 15;
   return h;
}

// ---------------------------------------------------------------- scene
#define SMP_MAGIC 0x53574545504d4153ull // reference-side sampler object (API samplers)
struct Tex {
   int fmt = 70, w = 0, h = 0;
   std::vector<uint8_t> data; // tight rows
};
struct Smp {
   uint64_t magic = SMP_MAGIC;
   se_samp s{};
};
struct Scene {
   std::string name, vs_lib, vs_fn, vs_bc, fs_lib, fs_fn, fs_bc;
   int W = 32, H = 32, nrt = 1, tol = 1;
   uint32_t seed = 1, timeout_ms = 1000;
   double vp[6] = {0, 0, 32, 32, 0, 1};
   int stride = 0, nvert = 3;
   uint32_t tex_pitch_align = 0; // bytes, 0: sweep-emit's default (Mesa's fd5 layout)
   int diag_mesa = -1;           // "diag MESA COMPAT": a diagnostic variant's emitter choices
   uint32_t diag_compat = 0;
   std::vector<uint8_t> vbuf;
   std::map<int, std::pair<int, int>> attrs; // location -> MTLVertexFormat, offset
   std::map<int, std::vector<uint8_t>> bufs[2];
   std::map<int, Tex> tex[2];
   std::map<int, Smp> smp[2];
};

static std::vector<uint8_t>
hexbytes(std::istringstream &in)
{
   std::vector<uint8_t> out;
   std::string w;
   while (in >> w) {
      if (w.size() % 2)
         die("odd hex string");
      for (size_t i = 0; i < w.size(); i += 2)
         out.push_back((uint8_t)strtoul(w.substr(i, 2).c_str(), nullptr, 16));
   }
   return out;
}

static int
stage_no(const std::string &s)
{
   if (s == "vs")
      return 0;
   if (s == "fs")
      return 1;
   die("stage " + s);
}

static Scene
load_scene(const char *path)
{
   Scene s;
   std::ifstream f(path);
   if (!f)
      die(std::string("cannot read ") + path);
   std::string line;
   while (std::getline(f, line)) {
      if (line.empty() || line[0] == '#')
         continue;
      std::istringstream in(line);
      std::string k;
      in >> k;
      if (k == "name") {
         in >> s.name;
      } else if (k == "vs") {
         in >> s.vs_lib >> s.vs_fn >> s.vs_bc;
      } else if (k == "fs") {
         in >> s.fs_lib >> s.fs_fn >> s.fs_bc;
      } else if (k == "target") {
         in >> s.W >> s.H >> s.nrt >> s.seed;
      } else if (k == "viewport") {
         for (double &d : s.vp)
            in >> d;
      } else if (k == "tol") {
         in >> s.tol;
      } else if (k == "timeout") {
         in >> s.timeout_ms;
      } else if (k == "diag") {
         in >> s.diag_mesa >> s.diag_compat;
      } else if (k == "texalign") {
         in >> s.tex_pitch_align;
         if (s.tex_pitch_align % 64)
            die("texalign: not a multiple of 64");
      } else if (k == "vbuf") {
         in >> s.stride >> s.nvert;
         s.vbuf = hexbytes(in);
      } else if (k == "attr") {
         int loc, fmt, off;
         in >> loc >> fmt >> off;
         s.attrs[loc] = {fmt, off};
      } else if (k == "buffer") {
         std::string st;
         int idx;
         in >> st >> idx;
         s.bufs[stage_no(st)][idx] = hexbytes(in);
      } else if (k == "texture") {
         std::string st;
         int idx;
         Tex t;
         in >> st >> idx >> t.fmt >> t.w >> t.h;
         t.data = hexbytes(in);
         if ((int)t.data.size() != t.w * t.h * 4)
            die("texture size");
         s.tex[stage_no(st)][idx] = t;
      } else if (k == "sampler") {
         std::string st;
         int idx, v[7];
         in >> st >> idx;
         for (int &x : v)
            in >> x;
         Smp m;
         m.s.bound = 1;
         m.s.minf = (uint8_t)v[0], m.s.magf = (uint8_t)v[1], m.s.mipf = (uint8_t)v[2];
         m.s.s = (uint8_t)v[3], m.s.t = (uint8_t)v[4], m.s.r = (uint8_t)v[5], m.s.unnorm = (uint8_t)v[6];
         s.smp[stage_no(st)][idx] = m;
      } else {
         die("scene: unknown line " + line);
      }
   }
   return s;
}

// ---------------------------------------------------------------- per-pixel state for the JIT helpers
static int g_lane;                  // 0..3 within the quad (qy * 2 + qx)
static bool g_amb[4];               // lane result is ambiguous (texel boundary, ...)
static unsigned g_seq;              // derivative calls so far in this lane's run
static bool g_fine;                 // fine derivatives instead of coarse
struct DerivRec {
   int n = 0;
   bool set[4] = {};
   float v[4][4] = {};
};
static std::vector<DerivRec> g_prev, g_cur;
static bool g_diverged;
static unsigned g_samples, g_ambiguous_samples, g_exact_edges;
static bool g_linear_used, g_deriv_used;
static bool g_no_perturb; // SWEEPREF_NO_PERTURB: no precision runs (emulation comparisons)
// SWEEPREF_EMU (comma list): emulate suspected hardware behaviour, for root-causing phone
// mismatches only (records built with it are not valid tests)
static std::string g_emu;
static bool
emu(const char *k)
{
   return (',' + g_emu + ',').find(std::string(",") + k + ",") != std::string::npos;
}
// numeric emulation parameter "k=v" (or dflt)
static double
emuv(const char *k, double dflt)
{
   std::string e = ',' + g_emu + ',', key = std::string(",") + k + "=";
   size_t at = e.find(key);
   return at == std::string::npos ? dflt : atof(e.c_str() + at + key.size());
}
static int g_trace_x = -1, g_trace_y = -1, g_px[4][2];
static bool g_tracing;
static bool g_dumpin; // SWEEPREF_DUMPIN: print every lane's interpolated inputs (tools/oceangpu/ir3emu.py)
static double
quant(double v, double bits, int mode) // mode 0 round, 1 floor
{
   double sc = ldexp(1.0, (int)bits);
   return (mode ? floor(v * sc) : nearbyint(v * sc)) / sc;
}

static float
h2f(uint16_t h)
{
   APFloat f(APFloat::IEEEhalf(), APInt(16, h));
   bool lost;
   f.convert(APFloat::IEEEsingle(), APFloat::rmNearestTiesToEven, &lost);
   return f.convertToFloat();
}

static uint16_t
f2h(double x)
{
   APFloat f((float)x); // via float, as a float-interpolating GPU rounds
   bool lost;
   f.convert(APFloat::IEEEhalf(), APFloat::rmNearestTiesToEven, &lost);
   return (uint16_t)f.bitcastToAPInt().getZExtValue();
}

static void
texel(const Tex *t, int x, int y, float *out)
{
   const uint8_t *p = t->data.data() + ((size_t)y * t->w + x) * 4;
   float c[4];
   for (int i = 0; i < 4; i++)
      c[i] = (float)p[i] / 255.0f;
   if (t->fmt == 80) // BGRA in memory
      out[0] = c[2], out[1] = c[1], out[2] = c[0], out[3] = c[3];
   else
      memcpy(out, c, sizeof c);
}

// Metal address modes (MTLSamplerAddressMode numbering); returns false for "outside -> zero"
static bool
wrap(int mode, int i, int n, int &out)
{
   switch (mode) {
   case 0: // clamp to edge
      out = i < 0 ? 0 : i >= n ? n - 1 : i;
      return true;
   case 2: // repeat
      out = ((i % n) + n) % n;
      return true;
   case 3: { // mirror repeat
      int p = ((i % (2 * n)) + 2 * n) % (2 * n);
      out = p < n ? p : 2 * n - 1 - p;
      return true;
   }
   case 1: { // mirror clamp to edge
      int m = i < 0 ? -1 - i : i;
      out = m >= n ? n - 1 : m;
      return true;
   }
   case 4: // clamp to zero
   case 5: // clamp to border colour (transparent black)
      if (i < 0 || i >= n)
         return false;
      out = i;
      return true;
   }
   die("address mode " + std::to_string(mode));
}

static void
fetch_wrapped(const Tex *t, const se_samp &s, int x, int y, float *out)
{
   int xx, yy;
   if (!wrap(s.s, x, t->w, xx) || !wrap(s.t, y, t->h, yy)) {
      out[0] = out[1] = out[2] = out[3] = 0;
      return;
   }
   texel(t, xx, yy, out);
}

static Scene *g_fs_scene; // for the s16wrap emulation
// precision runs: added to bilinear results (the TP's fixed-point weights; boot 96: alpha
// thresholds 0.04/255 from a bilinear alpha flipped on the GPU)
static float g_lin_pert;

extern "C" void
sweep_sample_2d(const Tex *t, const void *smp, float u, float v, int ox, int oy, float *out)
{
   se_samp s;
   uint64_t first;
   memcpy(&first, smp, 8);
   if (first == SMP_MAGIC) {
      s = ((const Smp *)smp)->s;
   } else if (se_decode_csamp(first, &s)) {
      fprintf(stderr, "sweepref: constexpr sampler %#llx not decoded\n", (unsigned long long)first);
      exit(3);
   }
   g_samples++;
   if (first != SMP_MAGIC && emu("s16wrap") && g_fs_scene) {
      // emulation: s#16 + k reads sampler slot k (a 4-bit sampler index): the API sampler bound
      // there, or fd5's dummy sampler (all zero: nearest, repeat)
      int k = 0;
      if (const char *e = getenv("SWEEPREF_CSAMP")) { // the constexpr sampler words in s# order
         std::string l = e;
         char want[32];
         snprintf(want, sizeof want, "%llx", (unsigned long long)first);
         size_t at = l.find(want);
         k = at == std::string::npos ? 0 : (int)std::count(l.begin(), l.begin() + at, ',');
      }
      auto it = g_fs_scene->smp[1].find(k);
      if (it != g_fs_scene->smp[1].end())
         s = it->second.s;
      else
         s = se_samp{}, s.bound = 1, s.s = s.t = s.r = 2;
   }
   if (emu("unnorm_ignored"))
      s.unnorm = 0;
   if (first != SMP_MAGIC && emuv("cwrap", -1) >= 0) // constexpr samplers' address mode (MTL numbering)
      s.s = s.t = (uint8_t)emuv("cwrap", 0);
   if (first != SMP_MAGIC && emuv("cfilt", -1) >= 0) // constexpr samplers' min/mag filter
      s.minf = s.magf = (uint8_t)emuv("cfilt", 0);
   double fu = s.unnorm ? (double)u : (double)u * t->w, fv = s.unnorm ? (double)v : (double)v * t->h;
   fu += ox, fv += oy;
   if (s.unnorm && emu("unnorm_round"))
      fu += 0.5, fv += 0.5;
   if (s.unnorm && emu("unnorm_m05"))
      fu -= 0.5, fv -= 0.5;
   if (s.unnorm && emu("unnorm_x2"))
      fu *= 2, fv *= 2;
   if (s.unnorm && emu("unnorm_half"))
      fu *= 0.5, fv *= 0.5;
   // single-level textures: LOD only picks min vs mag filter; every sampler here has min == mag
   if (s.minf != s.magf)
      die("sampler with different min and mag filters");
   if (!s.magf) {
      for (double c : {fu, fv}) {
         double m = fabs(c - nearbyint(c));
         // exactly on a boundary is exact on the GPU too (fragcoord dithers); an interpolated
         // coordinate that lands on one is caught by the precision runs (varying +- 1 ulp)
         if (m > 0 && m < 1.0 / 64) {
            g_amb[g_lane] = true;
            g_ambiguous_samples++;
         }
      }
      if (double b = emuv("subtex", 0))
         fu = quant(fu, b, emu("subtexfloor")), fv = quant(fv, b, emu("subtexfloor"));
      fu += emuv("nearbias", 0), fv += emuv("nearbias", 0);
      fetch_wrapped(t, s, (int)floor(fu), (int)floor(fv), out);
      if (g_tracing && g_px[g_lane][0] == g_trace_x && g_px[g_lane][1] == g_trace_y)
         printf("trace lane %d nearest %p uv %.6f %.6f texel %.4f %.4f -> %.5f %.5f %.5f %.5f\n", g_lane, (void *)t, u,
                v, fu, fv, out[0] * 255, out[1] * 255, out[2] * 255, out[3] * 255);
      return;
   }
   g_linear_used = true;
   double x = fu - 0.5 + emuv("linbias", 0), y = fv - 0.5 + emuv("linbias", 0);
   if (double b = emuv("subtex", 0)) // texel-space coordinate in fixed point
      x = quant(x, b, emu("subtexfloor")), y = quant(y, b, emu("subtexfloor"));
   int x0 = (int)floor(x), y0 = (int)floor(y);
   double ax = x - x0, ay = y - y0;
   if (double b = emuv("linq", 0)) // filter weights in fixed point
      ax = quant(ax, b, emu("linqfloor")), ay = quant(ay, b, emu("linqfloor"));
   float c[4][4];
   fetch_wrapped(t, s, x0, y0, c[0]);
   fetch_wrapped(t, s, x0 + 1, y0, c[1]);
   fetch_wrapped(t, s, x0, y0 + 1, c[2]);
   fetch_wrapped(t, s, x0 + 1, y0 + 1, c[3]);
   for (int i = 0; i < 4; i++)
      out[i] = (float)((c[0][i] * (1 - ax) + c[1][i] * ax) * (1 - ay) + (c[2][i] * (1 - ax) + c[3][i] * ax) * ay) +
               g_lin_pert;
   if (g_tracing && g_px[g_lane][0] == g_trace_x && g_px[g_lane][1] == g_trace_y)
      printf("trace lane %d linear %p uv %.6f %.6f texel %.4f %.4f -> %.5f %.5f %.5f %.5f\n", g_lane, (void *)t, u, v,
             x, y, out[0] * 255, out[1] * 255, out[2] * 255, out[3] * 255);
}

extern "C" void
sweep_read_2d(const Tex *t, int x, int y, float *out)
{
   if (x < 0 || y < 0 || x >= t->w || y >= t->h) {
      out[0] = out[1] = out[2] = out[3] = 0;
      return;
   }
   texel(t, x, y, out);
}

extern "C" int
sweep_tex_size(const Tex *t, int which, int lod)
{
   int n = which ? t->h : t->w;
   if (emu("sizelod"))
      n = std::max(1, n >> std::max(0, lod));
   return n;
}

// kind 0 dfdx, 1 dfdy, 2 fwidth
extern "C" void
sweep_deriv(int kind, int n, const float *in, float *out)
{
   g_deriv_used = true;
   unsigned s = g_seq++;
   if (g_cur.size() <= s)
      g_cur.resize(s + 1);
   DerivRec &c = g_cur[s];
   if (c.n && c.n != n)
      g_diverged = true;
   c.n = n;
   c.set[g_lane] = true;
   for (int i = 0; i < n; i++)
      c.v[g_lane][i] = in[i];
   const DerivRec *p = s < g_prev.size() && g_prev[s].n == n ? &g_prev[s] : nullptr;
   int qx = g_lane & 1, qy = g_lane >> 1;
   for (int i = 0; i < n; i++) {
      float v[4];
      for (int l = 0; l < 4; l++)
         v[l] = p && p->set[l] ? p->v[l][i] : in[i];
      v[g_lane] = in[i];
      float dx, dy;
      if (g_fine) {
         dx = v[qy * 2 + 1] - v[qy * 2];
         dy = v[2 + qx] - v[qx];
      } else {
         dx = v[1] - v[0];
         dy = v[2] - v[0];
      }
      out[i] = kind == 0 ? dx : kind == 1 ? dy : fabsf(dx) + fabsf(dy);
   }
}

// ---------------------------------------------------------------- module preparation
struct ArgInfo {
   std::string kind, name; // air.vertex_input / air.buffer / ... ; varying name for fragment inputs
   int loc = -1;
   bool unused = false;
   std::string interp = "perspective";
   Type *ty = nullptr;
};
struct OutInfo {
   std::string kind, name;
   int rt = -1;
   Type *ty = nullptr;
};
struct Stage {
   std::string stage;
   Function *fn = nullptr;
   std::vector<ArgInfo> args;
   std::vector<OutInfo> outs;
   std::string wrapper;
};

static std::string
mdstr(const MDNode *n, unsigned i)
{
   if (i < n->getNumOperands())
      if (auto *s = dyn_cast_or_null<MDString>(n->getOperand(i).get()))
         return s->getString().str();
   return "";
}

static int64_t
mdint(const MDNode *n, unsigned i)
{
   auto *c = i < n->getNumOperands() ? mdconst::dyn_extract_or_null<ConstantInt>(n->getOperand(i)) : nullptr;
   if (!c)
      die("metadata operand is not an integer");
   return c->getSExtValue();
}

static Stage
parse_stage(Module &M, const char *mdname, const char *st)
{
   Stage s;
   s.stage = st;
   NamedMDNode *nmd = M.getNamedMetadata(mdname);
   if (!nmd || nmd->getNumOperands() != 1)
      die(std::string("module has no single !") + mdname);
   MDNode *e = nmd->getOperand(0);
   s.fn = mdconst::dyn_extract<Function>(e->getOperand(0));
   auto *outs = cast<MDNode>(e->getOperand(1));
   auto *args = cast<MDNode>(e->getOperand(2));
   for (unsigned i = 0; i < args->getNumOperands(); i++) {
      auto *a = cast<MDNode>(args->getOperand(i));
      ArgInfo ai;
      if ((unsigned)mdint(a, 0) != i)
         die("argument metadata out of order");
      ai.kind = mdstr(a, 1);
      for (unsigned k = 2; k < a->getNumOperands(); k++) {
         std::string t = mdstr(a, k);
         if (t == "air.location_index")
            ai.loc = (int)mdint(a, k + 1);
         else if (t == "air.arg_unused")
            ai.unused = true;
         else if (t == "air.flat")
            ai.interp = "flat";
         else if (t == "air.no_perspective")
            ai.interp = "no_perspective";
      }
      if (ai.kind == "air.fragment_input")
         ai.name = mdstr(a, 2);
      if (ai.kind == "air.render_target")
         ai.loc = (int)mdint(a, 2);
      ai.ty = s.fn->getArg(i)->getType();
      s.args.push_back(ai);
   }
   Type *rt = s.fn->getReturnType();
   for (unsigned i = 0; i < outs->getNumOperands(); i++) {
      auto *o = cast<MDNode>(outs->getOperand(i));
      OutInfo oi;
      oi.kind = mdstr(o, 0);
      if (oi.kind == "air.vertex_output")
         oi.name = mdstr(o, 1);
      if (oi.kind == "air.render_target")
         oi.rt = (int)mdint(o, 1);
      if (oi.kind == "air.function_constant")
         skip("predicated outputs (function constants)");
      oi.ty = isa<StructType>(rt) ? rt->getStructElementType(i) : rt;
      s.outs.push_back(oi);
   }
   return s;
}

// Precision perturbation (docs/metal-shader-sweep.md §11): every division and transcendental
// result is multiplied by sweep_pert[0] (float) / sweep_pert[1] (half), 1 in the normal run and
// 1 +- one ulp in two extra runs; a pixel whose result then moves by more than the tolerance
// depends on approximation precision the GPU does not share (rcp + mul, its SFU) and is "don't care"
extern "C" {
float sweep_pert[2] = {1.0f, 1.0f};
}
// in the third and fourth precision runs a varying's odd components move the other way: the GPU's
// interpolation errors are independent per component (asg_frag_lpf: floor(tc - 0.5) at tc = (15.5,
// 6.5) exactly, the GPU's u above and v below the half texel; sweep boot 102, §13)
static bool g_var_alt;
// air2ir3's rule (tools/metalsh/air2ir3.cpp half_bits_observed): a float -> half conversion whose
// result reaches a bitcast to an integer or a store rounds to nearest even (cov (even)); the others
// are plain covs, folded into the ALU op that makes the float, and the A5xx rounds those toward zero
// (sweep boot 102, edr_scale_lpf; docs/metal-shader-sweep.md section 13). Those are one half ulp off
// RNE at most: the precision runs move them by one half ulp.
static bool
half_bits_observed(const Value *v)
{
   std::vector<const Value *> work{v};
   std::set<const Value *> seen;
   while (!work.empty()) {
      const Value *x = work.back();
      work.pop_back();
      if (!seen.insert(x).second)
         continue;
      for (const User *u : x->users()) {
         if (isa<StoreInst>(u) && cast<StoreInst>(u)->getValueOperand() == x)
            return true;
         if (auto *bc = dyn_cast<BitCastInst>(u)) {
            if (bc->getDestTy()->isIntOrIntVectorTy())
               return true;
            continue;
         }
         if (isa<ShuffleVectorInst>(u) || isa<ExtractElementInst>(u) || isa<InsertElementInst>(u) ||
             isa<PHINode>(u) || isa<SelectInst>(u) || isa<InsertValueInst>(u) || isa<ExtractValueInst>(u))
            work.push_back(u);
      }
   }
   return false;
}

static bool
f16_conversion_rtz(const Instruction *I)
{
   if (!I->getType()->getScalarType()->isHalfTy())
      return false;
   bool conv = I->getOpcode() == Instruction::FPTrunc;
   if (auto *ci = dyn_cast<CallInst>(I))
      if (Function *f = ci->getCalledFunction())
         conv = f->getName().starts_with("air.convert.f.") && ci->arg_size() == 1 &&
                ci->getArgOperand(0)->getType()->getScalarType()->isFloatTy();
   return conv && !half_bits_observed(I);
}

static Value *
perturb(IRBuilder<> &b, Module &M, Value *v)
{
   Type *t = v->getType(), *e = t->getScalarType();
   if (!e->isFloatTy() && !e->isHalfTy())
      return v;
   GlobalVariable *g = M.getNamedGlobal("sweep_pert");
   if (!g)
      g = new GlobalVariable(M, ArrayType::get(Type::getFloatTy(M.getContext()), 2), false,
                             GlobalValue::ExternalLinkage, nullptr, "sweep_pert");
   Value *k = b.CreateLoad(Type::getFloatTy(M.getContext()),
                           b.CreateConstGEP2_32(g->getValueType(), g, 0, e->isHalfTy() ? 1 : 0));
   k = b.CreateFPCast(k, e);
   if (auto *vt = dyn_cast<FixedVectorType>(t))
      k = b.CreateVectorSplat(vt->getNumElements(), k);
   return b.CreateFMul(v, k);
}

static void
strip_fast_math(Module &M)
{
   for (Function &F : M) {
      for (const char *a : {"unsafe-fp-math", "no-infs-fp-math", "no-nans-fp-math", "no-signed-zeros-fp-math",
                            "less-precise-fpmad", "approx-func-fp-math"})
         F.removeFnAttr(a);
      for (BasicBlock &B : F)
         for (Instruction &I : B) {
            if (isa<FPMathOperator>(&I))
               I.copyFastMathFlags(FastMathFlags());
            // a return struct built on undef (CA's std_vert0_lph leaves texcoord0_0 undef):
            // fields never inserted read 0, as ir3 compiles them (gen-sweep.py does not pair such
            // a varying, this only keeps the reference deterministic)
            if (auto *iv = dyn_cast<InsertValueInst>(&I))
               if (isa<UndefValue>(iv->getAggregateOperand()))
                  iv->setOperand(0, Constant::getNullValue(iv->getType()));
         }
   }
   std::vector<Instruction *> fdivs;
   for (Function &F : M)
      for (BasicBlock &B : F)
         for (Instruction &I : B)
            if (I.getOpcode() == Instruction::FDiv || f16_conversion_rtz(&I))
               fdivs.push_back(&I);
   for (Instruction *I : fdivs) {
      IRBuilder<> b(I->getNextNode());
      Instruction *tmp = cast<Instruction>(b.CreateFreeze(UndefValue::get(I->getType())));
      I->replaceAllUsesWith(tmp);
      Value *m = perturb(b, M, I);
      tmp->replaceAllUsesWith(m);
      tmp->eraseFromParent();
   }
   if (emu("rcpdiv")) { // emulation: x / y as ir3 does it, x * rcp(y), each rounded to the type
      std::vector<Instruction *> divs;
      for (Function &F : M)
         for (BasicBlock &B : F)
            for (Instruction &I : B)
               if (I.getOpcode() == Instruction::FDiv)
                  divs.push_back(&I);
      for (Instruction *I : divs) {
         IRBuilder<> b(I);
         Value *r = b.CreateFDiv(ConstantFP::get(I->getType(), 1.0), I->getOperand(1));
         Value *m = b.CreateFMul(I->getOperand(0), r);
         I->replaceAllUsesWith(m);
         I->eraseFromParent();
      }
   }
}

static unsigned
nelem(Type *t)
{
   auto *v = dyn_cast<FixedVectorType>(t);
   return v ? v->getNumElements() : 1;
}

static std::set<std::string> g_transcendental;

// bodies for the air.* functions the shader calls
static void
implement_air(Module &M)
{
   LLVMContext &C = M.getContext();
   Type *f32 = Type::getFloatTy(C), *i32 = Type::getInt32Ty(C);
   PointerType *p0 = PointerType::get(C, 0);
   FunctionCallee sample = M.getOrInsertFunction(
      "sweep_sample_2d", FunctionType::get(Type::getVoidTy(C), {p0, p0, f32, f32, i32, i32, p0}, false));
   FunctionCallee readt =
      M.getOrInsertFunction("sweep_read_2d", FunctionType::get(Type::getVoidTy(C), {p0, i32, i32, p0}, false));
   FunctionCallee tsize = M.getOrInsertFunction("sweep_tex_size", FunctionType::get(i32, {p0, i32, i32}, false));
   FunctionCallee deriv =
      M.getOrInsertFunction("sweep_deriv", FunctionType::get(Type::getVoidTy(C), {i32, i32, p0, p0}, false));
   std::vector<std::string> missing;
   for (Function &F : M) {
      if (!F.isDeclaration() || !F.getName().starts_with("air."))
         continue;
      std::string name = F.getName().str();
      std::string op = name.substr(4, name.find('.', 4) - 4);
      for (const char *pre : {"fast_", "precise_"})
         if (op.rfind(pre, 0) == 0)
            op = op.substr(strlen(pre));
      F.removeFnAttr(Attribute::Memory);
      for (User *u : F.users())
         if (auto *cb = dyn_cast<CallBase>(u))
            cb->removeFnAttr(Attribute::Memory);
      BasicBlock *bb = BasicBlock::Create(C, "entry", &F);
      IRBuilder<> b(bb);
      auto arg = [&](unsigned i) -> Value * { return F.getArg(i); };
      Type *rt = F.getReturnType();
      Value *r = nullptr;
      bool fp = rt->isFPOrFPVectorTy();
      static const std::map<std::string, Intrinsic::ID> un = {
         {"floor", Intrinsic::floor}, {"ceil", Intrinsic::ceil}, {"trunc", Intrinsic::trunc},
         {"sqrt", Intrinsic::sqrt},   {"rint", Intrinsic::rint}, {"exp2", Intrinsic::exp2},
         {"log2", Intrinsic::log2},   {"sin", Intrinsic::sin},   {"cos", Intrinsic::cos},
         {"exp", Intrinsic::exp},     {"log", Intrinsic::log},   {"round", Intrinsic::round}};
      if (op == "sqrt" || op == "rsqrt" || op == "exp2" || op == "log2" || op == "sin" || op == "cos" ||
          op == "exp" || op == "log" || op == "pow" || op == "powr" || op == "atan2")
         g_transcendental.insert(op);
      if ((op == "fmax" || op == "max") && fp) {
         r = b.CreateBinaryIntrinsic(Intrinsic::maxnum, arg(0), arg(1));
      } else if ((op == "fmin" || op == "min") && fp) {
         r = b.CreateBinaryIntrinsic(Intrinsic::minnum, arg(0), arg(1));
      } else if (op == "max" || op == "min") {
         bool s = name.find(".s.") != std::string::npos;
         Intrinsic::ID id = op == "max" ? (s ? Intrinsic::smax : Intrinsic::umax)
                                        : (s ? Intrinsic::smin : Intrinsic::umin);
         r = b.CreateBinaryIntrinsic(id, arg(0), arg(1));
      } else if (op == "clamp" && !fp) {
         bool s = name.find(".s.") != std::string::npos;
         r = b.CreateBinaryIntrinsic(s ? Intrinsic::smin : Intrinsic::umin,
                                     b.CreateBinaryIntrinsic(s ? Intrinsic::smax : Intrinsic::umax, arg(0), arg(1)),
                                     arg(2));
      } else if (op == "mix") { // x + (y - x) * a
         r = b.CreateFAdd(arg(0), b.CreateFMul(b.CreateFSub(arg(1), arg(0)), arg(2)));
      } else if (op == "saturate") {
         r = b.CreateBinaryIntrinsic(Intrinsic::minnum,
                                     b.CreateBinaryIntrinsic(Intrinsic::maxnum, arg(0), ConstantFP::get(rt, 0.0)),
                                     ConstantFP::get(rt, 1.0));
      } else if (op == "clamp") {
         r = b.CreateBinaryIntrinsic(Intrinsic::minnum, b.CreateBinaryIntrinsic(Intrinsic::maxnum, arg(0), arg(1)),
                                     arg(2));
      } else if (op == "fabs" || op == "abs") {
         r = b.CreateUnaryIntrinsic(Intrinsic::fabs, arg(0));
      } else if (un.count(op)) {
         r = b.CreateUnaryIntrinsic(un.at(op), arg(0));
      } else if (op == "rsqrt") {
         r = b.CreateFDiv(ConstantFP::get(rt, 1.0), b.CreateUnaryIntrinsic(Intrinsic::sqrt, arg(0)));
      } else if (op == "fract") {
         r = b.CreateFSub(arg(0), b.CreateUnaryIntrinsic(Intrinsic::floor, arg(0)));
      } else if (rt->getScalarType()->isHalfTy() && (emuv("hlog2m", 0) || emuv("hexp2m", 0)) &&
                 (op == "pow" || op == "powr" || op == "exp2" || op == "log2")) {
         // emulation of the half-precision SFU log2/exp2 (ir3 hlog2/hexp2): mode 1 returns 0,
         // 2 returns the operand; pow(x, y) = exp2(log2(x) * y) as ir3 lowers it
         auto f = [&](const char *k, Intrinsic::ID id, Value *x) -> Value * {
            int m = (int)emuv(k, 0);
            return m == 1 ? ConstantFP::get(x->getType(), 0.0) : m == 2 ? x : b.CreateUnaryIntrinsic(id, x);
         };
         if (op == "log2")
            r = f("hlog2m", Intrinsic::log2, arg(0));
         else if (op == "exp2")
            r = f("hexp2m", Intrinsic::exp2, arg(0));
         else
            r = f("hexp2m", Intrinsic::exp2, b.CreateFMul(f("hlog2m", Intrinsic::log2, arg(0)), arg(1)));
      } else if (op == "pow" || op == "powr") {
         r = b.CreateBinaryIntrinsic(Intrinsic::pow, arg(0), arg(1));
         if (op == "powr") {
            // IEEE powr (MSL): NaN for x < 0 and for powr(0, 0), where pow gives 1; the GPU's
            // exp2(y * log2(x)) gives NaN there too
            Value *z = ConstantFP::get(arg(0)->getType(), 0.0);
            Value *bad = b.CreateOr(b.CreateFCmpOLT(arg(0), z),
                                    b.CreateAnd(b.CreateFCmpOEQ(arg(0), z), b.CreateFCmpOEQ(arg(1), z)));
            r = b.CreateSelect(bad, ConstantFP::getNaN(rt), r);
         }
      } else if (op == "atan2") {
         r = b.CreateBinaryIntrinsic(Intrinsic::atan2, arg(0), arg(1));
      } else if (op == "fma") {
         r = b.CreateIntrinsic(Intrinsic::fma, {rt}, {arg(0), arg(1), arg(2)});
      } else if (op == "sign") {
         Value *one = ConstantFP::get(rt, 1.0), *m1 = ConstantFP::get(rt, -1.0), *z = ConstantFP::get(rt, 0.0);
         r = b.CreateSelect(b.CreateFCmpOGT(arg(0), z), one, b.CreateSelect(b.CreateFCmpOLT(arg(0), z), m1, z));
      } else if (op == "dot") {
         for (unsigned i = 0; i < nelem(arg(0)->getType()); i++) {
            Value *m = b.CreateFMul(b.CreateExtractElement(arg(0), i), b.CreateExtractElement(arg(1), i));
            r = r ? b.CreateFAdd(r, m) : m;
         }
      } else if (op == "any" || op == "all") {
         r = op == "any" ? b.CreateOrReduce(arg(0)) : b.CreateAndReduce(arg(0));
      } else if (op == "convert") {
         // air.convert.<dst sign>.<dst type>.<src sign>.<src type>
         std::vector<std::string> p;
         std::stringstream ss(name);
         for (std::string t; std::getline(ss, t, '.');)
            p.push_back(t);
         Value *x = arg(0);
         Type *st = x->getType();
         if (rt->getScalarType()->isIntegerTy(1)) // to bool: x != 0 (C++/MSL), not a truncation
            r = st->isFPOrFPVectorTy() ? b.CreateFCmpUNE(x, Constant::getNullValue(st))
                                       : b.CreateICmpNE(x, Constant::getNullValue(st));
         else if (rt->isFPOrFPVectorTy() && st->isFPOrFPVectorTy()) {
            r = b.CreateFPCast(x, rt);
            if (emu("f16rtz") && rt->getScalarType()->isHalfTy() && st->getScalarType()->isFloatTy()) {
               // emulation: float -> half rounds toward zero (step the RNE result back one ulp
               // towards zero when it is larger in magnitude than the source)
               Value *e = b.CreateFPExt(r, st);
               Value *fab = b.CreateUnaryIntrinsic(Intrinsic::fabs, e), *xab = b.CreateUnaryIntrinsic(Intrinsic::fabs, x);
               Type *it = rt->getWithNewType(b.getInt16Ty());
               Value *ri = b.CreateBitCast(r, it);
               Value *dn = b.CreateBitCast(b.CreateSub(ri, ConstantInt::get(it, 1)), rt);
               r = b.CreateSelect(b.CreateFCmpOGT(fab, xab), dn, r);
            }
         }
         else if (rt->isFPOrFPVectorTy())
            r = p[4] == "s" ? b.CreateSIToFP(x, rt) : b.CreateUIToFP(x, rt);
         else if (st->isFPOrFPVectorTy())
            r = p[2] == "s" ? b.CreateFPToSI(x, rt) : b.CreateFPToUI(x, rt);
         else
            r = b.CreateIntCast(x, rt, p[4] == "s");
      } else if (op == "unpack" && name.find("unorm4x8") != std::string::npos) {
         Value *x = arg(0);
         Value *v = UndefValue::get(FixedVectorType::get(f32, 4));
         for (unsigned i = 0; i < 4; i++) {
            Value *byte = b.CreateAnd(b.CreateLShr(x, 8 * i), 0xff);
            v = b.CreateInsertElement(v, b.CreateFDiv(b.CreateUIToFP(byte, f32), ConstantFP::get(f32, 255.0)), i);
         }
         r = b.CreateFPCast(v, rt);
      } else if (op == "dfdx" || op == "dfdy" || op == "fwidth") {
         Type *at = FixedVectorType::get(f32, 4);
         Value *in = b.CreateAlloca(at), *out = b.CreateAlloca(at);
         Value *x = arg(0);
         unsigned n = nelem(rt);
         Value *v = UndefValue::get(at);
         for (unsigned i = 0; i < n; i++) {
            Value *e = n > 1 || isa<FixedVectorType>(rt) ? b.CreateExtractElement(x, i) : x;
            v = b.CreateInsertElement(v, b.CreateFPCast(e, f32), i);
         }
         b.CreateStore(v, in);
         b.CreateCall(deriv, {b.getInt32(op == "dfdx" ? 0 : op == "dfdy" ? 1 : 2), b.getInt32(n), in, out});
         Value *o = b.CreateLoad(at, out);
         Type *et = rt->getScalarType();
         if (isa<FixedVectorType>(rt)) {
            r = UndefValue::get(rt);
            for (unsigned i = 0; i < n; i++)
               r = b.CreateInsertElement(r, b.CreateFPCast(b.CreateExtractElement(o, i), et), i);
         } else {
            r = b.CreateFPCast(b.CreateExtractElement(o, (uint64_t)0), et);
         }
      } else if (op == "get_width_texture_2d" || op == "get_height_texture_2d") {
         Value *t = b.CreateAddrSpaceCast(arg(0), p0);
         r = b.CreateCall(tsize, {t, b.getInt32(op == "get_height_texture_2d"),
                                  F.arg_size() > 1 ? b.CreateIntCast(arg(1), i32, false) : b.getInt32(0)});
         r = b.CreateIntCast(r, rt, false);
      } else if (op == "read_texture_2d") {
         Value *out = b.CreateAlloca(FixedVectorType::get(f32, 4));
         Value *t = b.CreateAddrSpaceCast(arg(0), p0);
         Value *c = arg(1);
         b.CreateCall(readt, {t, b.CreateIntCast(b.CreateExtractElement(c, (uint64_t)0), i32, false),
                              b.CreateIntCast(b.CreateExtractElement(c, (uint64_t)1), i32, false), out});
         Value *v = b.CreateLoad(FixedVectorType::get(f32, 4), out);
         if (auto *st = dyn_cast<StructType>(rt)) {
            Type *vt = st->getElementType(0);
            r = b.CreateInsertValue(UndefValue::get(rt), b.CreateFPCast(v, vt), 0);
            r = b.CreateInsertValue(r, Constant::getNullValue(st->getElementType(1)), 1);
         } else {
            r = b.CreateFPCast(v, rt);
         }
      } else if (op == "sample_texture_2d") {
         // { <4 x T>, i8 } (tex, smp, float2 coord, i1, int2 offset, i1 lod_is_level, float lod, float min_lod, i32)
         Value *out = b.CreateAlloca(FixedVectorType::get(f32, 4)); // 16-byte aligned
         Value *tex = b.CreateAddrSpaceCast(arg(0), p0), *smp = b.CreateAddrSpaceCast(arg(1), p0);
         Value *off = arg(4);
         b.CreateCall(sample, {tex, smp, b.CreateExtractElement(arg(2), (uint64_t)0),
                               b.CreateExtractElement(arg(2), (uint64_t)1),
                               b.CreateExtractElement(off, (uint64_t)0), b.CreateExtractElement(off, (uint64_t)1),
                               out});
         Value *v = b.CreateLoad(FixedVectorType::get(f32, 4), out);
         auto *st = cast<StructType>(rt);
         Type *vt = st->getElementType(0);
         if (vt != v->getType())
            v = b.CreateFPCast(v, vt);
         r = b.CreateInsertValue(UndefValue::get(rt), v, 0);
         r = b.CreateInsertValue(r, ConstantInt::get(st->getElementType(1), 0), 1);
      } else {
         missing.push_back(name);
         b.CreateUnreachable();
         continue;
      }
      if (r->getType() != rt)
         die(name + ": body type mismatch");
      // a half dot: its summation order, and so its last bit, is the compiler's (pl250: a half
      // luminance dot 0.0156 texel from a nearest texel boundary; sweep boot 102, §13). Not fma or
      // mix: CA chains 16 of them (downsample_8), and an ulp on each adds up past the tolerance
      if (g_transcendental.count(op) || (op == "dot" && rt->getScalarType()->isHalfTy()))
         r = perturb(b, M, r);
      b.CreateRet(r);
      F.setLinkage(GlobalValue::InternalLinkage);
   }
   if (!missing.empty()) {
      std::string m = "air functions without a CPU implementation:";
      for (auto &x : missing)
         m += " " + x;
      skip(m);
   }
}

// void <wrapper>(ptr args, ptr ret): argument i at args + 32 i, output k at ret + 32 k
static void
make_wrapper(Module &M, Stage &s)
{
   LLVMContext &C = M.getContext();
   PointerType *p0 = PointerType::get(C, 0);
   s.wrapper = "sweep_wrap_" + s.stage;
   Function *w = Function::Create(FunctionType::get(Type::getVoidTy(C), {p0, p0}, false),
                                  GlobalValue::ExternalLinkage, s.wrapper, M);
   IRBuilder<> b(BasicBlock::Create(C, "entry", w));
   std::vector<Value *> av;
   for (unsigned i = 0; i < s.fn->arg_size(); i++) {
      Type *t = s.fn->getArg(i)->getType();
      Value *slot = b.CreateConstGEP1_32(Type::getInt8Ty(C), w->getArg(0), 32 * i);
      if (auto *pt = dyn_cast<PointerType>(t)) {
         Value *p = b.CreateAlignedLoad(p0, slot, Align(8));
         av.push_back(pt->getAddressSpace() ? b.CreateAddrSpaceCast(p, pt) : p);
      } else {
         av.push_back(b.CreateAlignedLoad(t, slot, Align(16)));
      }
   }
   Value *r = b.CreateCall(s.fn, av);
   Type *rt = s.fn->getReturnType();
   if (!rt->isVoidTy()) {
      unsigned n = isa<StructType>(rt) ? rt->getStructNumElements() : 1;
      for (unsigned k = 0; k < n; k++) {
         Value *v = isa<StructType>(rt) ? b.CreateExtractValue(r, k) : r;
         b.CreateAlignedStore(v, b.CreateConstGEP1_32(Type::getInt8Ty(C), w->getArg(1), 32 * k), Align(16));
      }
   }
   b.CreateRetVoid();
}

// ---------------------------------------------------------------- value marshalling
struct alignas(32) Slot {
   uint8_t b[32];
};

static void
put(Slot &s, Type *t, const double *x)
{
   Type *e = t->getScalarType();
   memset(s.b, 0, sizeof s.b);
   for (unsigned i = 0; i < nelem(t); i++) {
      if (e->isFloatTy()) {
         float f = (float)x[i];
         memcpy(s.b + 4 * i, &f, 4);
      } else if (e->isHalfTy()) {
         uint16_t h = f2h(x[i]);
         memcpy(s.b + 2 * i, &h, 2);
      } else if (e->isIntegerTy(32)) {
         int32_t v = (int32_t)llround(x[i]);
         memcpy(s.b + 4 * i, &v, 4);
      } else if (e->isIntegerTy(16)) {
         int16_t v = (int16_t)llround(x[i]);
         memcpy(s.b + 2 * i, &v, 2);
      } else if (e->isIntegerTy(8) || e->isIntegerTy(1)) {
         s.b[i] = (uint8_t)llround(x[i]);
      } else {
         die("unsupported interface type");
      }
   }
}

static void
get(const Slot &s, Type *t, double *x)
{
   Type *e = t->getScalarType();
   for (unsigned i = 0; i < 4; i++)
      x[i] = i == 3 ? 1.0 : 0.0;
   for (unsigned i = 0; i < nelem(t) && i < 4; i++) {
      if (e->isFloatTy()) {
         float f;
         memcpy(&f, s.b + 4 * i, 4);
         x[i] = f;
      } else if (e->isHalfTy()) {
         uint16_t h;
         memcpy(&h, s.b + 2 * i, 2);
         x[i] = h2f(h);
      } else if (e->isIntegerTy(32)) {
         int32_t v;
         memcpy(&v, s.b + 4 * i, 4);
         x[i] = v;
      } else if (e->isIntegerTy(16)) {
         int16_t v;
         memcpy(&v, s.b + 2 * i, 2);
         x[i] = v;
      } else {
         die("unsupported interface type");
      }
   }
}

static void
putptr(Slot &s, const void *p)
{
   memset(s.b, 0, sizeof s.b);
   memcpy(s.b, &p, sizeof p);
}

static std::vector<uint8_t> g_zero(65536);
static std::map<int, std::vector<uint8_t>> g_padded[2];

static void
bind_resources(const Stage &st, Scene &sc, std::vector<Slot> &a)
{
   int sn = st.stage == "fs";
   for (unsigned i = 0; i < st.args.size(); i++) {
      const ArgInfo &ai = st.args[i];
      if (ai.kind == "air.buffer") {
         auto it = sc.bufs[sn].find(ai.loc);
         if (it != sc.bufs[sn].end()) {
            auto &p = g_padded[sn][ai.loc];
            p = it->second;
            p.resize(65536); // reads past the bound size see zeroes
            putptr(a[i], p.data());
         } else {
            if (!ai.unused)
               skip(st.stage + " buffer " + std::to_string(ai.loc) + " not bound");
            putptr(a[i], g_zero.data());
         }
      } else if (ai.kind == "air.texture") {
         if (!sc.tex[sn].count(ai.loc)) {
            if (!ai.unused)
               skip(st.stage + ": texture " + std::to_string(ai.loc) + " not bound");
            putptr(a[i], g_zero.data());
         } else {
            putptr(a[i], &sc.tex[sn][ai.loc]);
         }
      } else if (ai.kind == "air.sampler") {
         if (!sc.smp[sn].count(ai.loc)) {
            if (!ai.unused)
               skip(st.stage + ": sampler " + std::to_string(ai.loc) + " not bound");
            putptr(a[i], g_zero.data());
         } else {
            putptr(a[i], &sc.smp[sn][ai.loc]);
         }
      }
   }
}

static void
fetch(const Scene &sc, int vtx, int loc, double *x)
{
   for (int i = 0; i < 4; i++)
      x[i] = i == 3 ? 1.0 : 0.0;
   auto it = sc.attrs.find(loc);
   if (it == sc.attrs.end())
      return; // not in the vertex descriptor: (0, 0, 0, 1)
   const uint8_t *p = sc.vbuf.data() + (size_t)vtx * sc.stride + it->second.second;
   int f = it->second.first;
   switch (f) {
   case 28: case 29: case 30: case 31: { // Float..Float4
      for (int i = 0; i < f - 27; i++) {
         float v;
         memcpy(&v, p + 4 * i, 4);
         x[i] = v;
      }
      break;
   }
   case 9: // UChar4Normalized
      for (int i = 0; i < 4; i++)
         x[i] = (double)((float)p[i] / 255.0f);
      break;
   default:
      die("vertex format " + std::to_string(f));
   }
}

static uint8_t
unorm8(double v)
{
   float f = (float)v;
   f = !(f > 0) ? 0 : f > 1 ? 1 : f; // NaN -> 0
   return (uint8_t)nearbyintf(f * 255.0f);
}

// ---------------------------------------------------------------- record
struct Rec {
   std::vector<uint8_t> b;
   uint32_t add(const void *p, size_t n, size_t al = 16)
   {
      while (b.size() % al)
         b.push_back(0);
      uint32_t off = (uint32_t)b.size();
      b.insert(b.end(), (const uint8_t *)p, (const uint8_t *)p + n);
      return off;
   }
   void put32(size_t at, uint32_t v) { memcpy(&b[at], &v, 4); }
};

int
main(int argc, char **argv)
{
   if (argc < 4)
      die("usage: sweepref CACHE SCENE OUT.rec [--mesa]");
   bool mesa = argc > 4 && !strcmp(argv[4], "--mesa");
   if (const char *e = getenv("SWEEPREF_EMU"))
      g_emu = e;
   g_no_perturb = getenv("SWEEPREF_NO_PERTURB") != nullptr;
   if (const char *e = getenv("SWEEPREF_TRACE")) // "x,y": print the samples of that pixel
      g_tracing = sscanf(e, "%d,%d", &g_trace_x, &g_trace_y) == 2;
   g_dumpin = getenv("SWEEPREF_DUMPIN") != nullptr;
   Scene sc = load_scene(argv[2]);
   g_fs_scene = &sc;
   if (sc.nrt < 1 || sc.nrt > SE_MAXRT)
      die("render target count");
   InitializeNativeTarget();
   InitializeNativeTargetAsmPrinter();

   auto ctxp = std::make_unique<LLVMContext>();
   LLVMContext &C = *ctxp;
   SMDiagnostic err;
   std::unique_ptr<Module> mv = parseIRFile(sc.vs_bc, err, C), mf = parseIRFile(sc.fs_bc, err, C);
   if (!mv || !mf) {
      err.print("sweepref", errs());
      return 1;
   }
   for (Module *m : {mv.get(), mf.get()})
      if (m->getNamedMetadata("air.function_constants"))
         skip("module has function constants");
   Stage vs = parse_stage(*mv, "air.vertex", "vs"), fs = parse_stage(*mf, "air.fragment", "fs");

   auto jtmb = orc::JITTargetMachineBuilder::detectHost();
   if (!jtmb)
      die(toString(jtmb.takeError()));
   auto dl = jtmb->getDefaultDataLayoutForTarget();
   if (!dl)
      die(toString(dl.takeError()));
   for (Module *m : {mv.get(), mf.get()}) {
      strip_fast_math(*m);
      implement_air(*m);
      m->setTargetTriple(jtmb->getTargetTriple());
      m->setDataLayout(*dl);
   }
   make_wrapper(*mv, vs);
   make_wrapper(*mf, fs);
   for (Module *m : {mv.get(), mf.get()})
      if (verifyModule(*m, &errs()))
         die("module does not verify after preparation");

   auto jit = orc::LLJITBuilder().setJITTargetMachineBuilder(std::move(*jtmb)).create();
   if (!jit)
      die(toString(jit.takeError()));
   auto &J = **jit;
   orc::SymbolMap syms;
   auto def = [&](const char *n, void *p) {
      syms[J.mangleAndIntern(n)] = {orc::ExecutorAddr::fromPtr(p), JITSymbolFlags::Exported | JITSymbolFlags::Callable};
   };
   def("sweep_sample_2d", (void *)&sweep_sample_2d);
   def("sweep_read_2d", (void *)&sweep_read_2d);
   def("sweep_tex_size", (void *)&sweep_tex_size);
   def("sweep_deriv", (void *)&sweep_deriv);
   def("sweep_pert", (void *)sweep_pert);
   if (auto e = J.getMainJITDylib().define(orc::absoluteSymbols(std::move(syms))))
      die(toString(std::move(e)));
   J.getMainJITDylib().addGenerator(
      cantFail(orc::DynamicLibrarySearchGenerator::GetForCurrentProcess(dl->getGlobalPrefix())));
   orc::ThreadSafeContext tsc(std::move(ctxp));
   for (auto *m : {&mv, &mf})
      if (auto e = J.addIRModule(orc::ThreadSafeModule(std::move(*m), tsc)))
         die(toString(std::move(e)));
   using WrapFn = void (*)(void *, void *);
   auto lv = J.lookup(vs.wrapper), lf = J.lookup(fs.wrapper);
   if (!lv || !lf)
      die("wrapper lookup failed");
   WrapFn run_vs = lv->toPtr<WrapFn>(), run_fs = lf->toPtr<WrapFn>();

   // ---- vertices
   if (sc.nvert != 3)
      die("one triangle per test");
   std::vector<Slot> va(vs.args.size()), vr(vs.outs.size());
   bind_resources(vs, sc, va);
   double pos[3][4], win[3][3];
   struct Vary {
      Type *ty;
      std::vector<Slot> v;
   };
   std::map<std::string, Vary> vary;
   for (int v = 0; v < 3; v++) {
      for (unsigned i = 0; i < vs.args.size(); i++) {
         const ArgInfo &ai = vs.args[i];
         double x[4] = {0, 0, 0, 0};
         if (ai.kind == "air.vertex_input") {
            fetch(sc, v, ai.loc, x);
            put(va[i], ai.ty, x);
         } else if (ai.kind == "air.vertex_id") {
            x[0] = v;
            put(va[i], ai.ty, x);
         } else if (ai.kind == "air.instance_id") {
            put(va[i], ai.ty, x);
         } else if (ai.kind != "air.buffer" && ai.kind != "air.texture" && ai.kind != "air.sampler") {
            skip("vertex argument kind " + ai.kind);
         }
      }
      run_vs(va.data(), vr.data());
      for (unsigned k = 0; k < vs.outs.size(); k++) {
         if (vs.outs[k].kind == "air.position") {
            get(vr[k], vs.outs[k].ty, pos[v]);
         } else if (vs.outs[k].kind == "air.vertex_output") {
            vary[vs.outs[k].name].ty = vs.outs[k].ty;
            vary[vs.outs[k].name].v.push_back(vr[k]);
         }
      }
      const double w = pos[v][3];
      if (!(w > 0) || !(fabs(pos[v][0]) <= w) || !(fabs(pos[v][1]) <= w) || !(pos[v][2] >= 0 && pos[v][2] <= w))
         skip("vertex " + std::to_string(v) + " outside the clip volume (no clipper here): (" +
              std::to_string(pos[v][0]) + ", " + std::to_string(pos[v][1]) + ", " + std::to_string(pos[v][2]) +
              ", " + std::to_string(w) + ")");
      // oa5_viewport_from_metal: x + w/2 + ndc w/2, y + h/2 - ndc h/2, znear + ndc (zfar - znear)
      win[v][0] = (float)(sc.vp[0] + sc.vp[2] / 2) + pos[v][0] / w * (float)(sc.vp[2] / 2);
      win[v][1] = (float)(sc.vp[1] + sc.vp[3] / 2) + pos[v][1] / w * (float)(-sc.vp[3] / 2);
      win[v][2] = sc.vp[4] + pos[v][2] / w * (sc.vp[5] - sc.vp[4]);
      printf("vertex %d: clip (%g, %g, %g, %g) -> window (%g, %g)\n", v, pos[v][0], pos[v][1], pos[v][2], pos[v][3],
             win[v][0], win[v][1]);
   }

   // ---- fragment setup
   std::vector<Slot> fa[4], fr[4];
   for (int l = 0; l < 4; l++) {
      fa[l].resize(fs.args.size());
      fr[l].resize(fs.outs.size());
      bind_resources(fs, sc, fa[l]);
   }
   int rt_out[SE_MAXRT];
   uint32_t chanmask[SE_MAXRT] = {0};
   for (int i = 0; i < SE_MAXRT; i++)
      rt_out[i] = -1;
   int nrt_written = 0;
   for (unsigned k = 0; k < fs.outs.size(); k++) {
      const OutInfo &o = fs.outs[k];
      if (o.kind != "air.render_target")
         skip("fragment output " + o.kind);
      if (o.rt < 0 || o.rt >= sc.nrt)
         skip("fragment output color(" + std::to_string(o.rt) + ") beyond the scene's render targets");
      rt_out[o.rt] = (int)k;
      chanmask[o.rt] = (1u << nelem(o.ty)) - 1;
      nrt_written++;
   }
   if (!nrt_written)
      skip("fragment function writes no colour");
   bool fbfetch = false;
   for (auto &ai : fs.args) {
      if (ai.kind == "air.fragment_input") {
         if (!vary.count(ai.name))
            die("varying " + ai.name + " not written by the vertex function");
         if (ai.interp != "flat" && !vary[ai.name].ty->getScalarType()->isFloatingPointTy())
            skip("interpolated integer varying");
      } else if (ai.kind == "air.render_target") {
         if (ai.loc < 0 || ai.loc >= sc.nrt)
            skip("reads color(" + std::to_string(ai.loc) + ") beyond the scene's render targets");
         fbfetch = true;
      } else if (ai.kind == "air.point_coord" || ai.kind == "air.front_facing" || ai.kind == "air.sample_id") {
         skip("fragment argument " + ai.kind);
      }
   }
   auto edge = [](const double *a, const double *b, double px, double py) {
      return (b[0] - a[0]) * (py - a[1]) - (b[1] - a[1]) * (px - a[0]);
   };
   double area = edge(win[0], win[1], win[2][0], win[2][1]);
   if (fabs(area) < 8)
      skip("degenerate triangle");
   const int W = sc.W, H = sc.H;
   const uint32_t pitch_px = ((W * 4 + 63) & ~63) / 4;
   auto init_px = [&](int rt, int x, int y) { return pattern((uint32_t)(y * pitch_px + x), sc.seed + rt); };
   std::vector<uint32_t> img[SE_MAXRT];
   for (int r = 0; r < sc.nrt; r++) {
      img[r].resize((size_t)W * H);
      for (int y = 0; y < H; y++)
         for (int x = 0; x < W; x++)
            img[r][(size_t)y * W + x] = init_px(r, x, y);
   }
   std::vector<uint8_t> mask((size_t)W * H, 0);
   std::vector<uint32_t> raw[SE_MAXRT]; // computed value of every touched pixel (any mask), for SWEEPREF_PIX
   for (int r = 0; r < sc.nrt; r++)
      raw[r].assign((size_t)W * H, 0);
   unsigned covered = 0, dontcare = 0, nan_px = 0, edge_px = 0, amb_px = 0, mode_px = 0, div_px = 0, prec_px = 0;

   // run one lane's fragment function at pixel (x, y)
   auto setup_lane = [&](int l, int x, int y) {
      g_px[l][0] = x, g_px[l][1] = y;
      double px = x + 0.5, py = y + 0.5;
      double b[3] = {edge(win[1], win[2], px, py) / area, edge(win[2], win[0], px, py) / area,
                     edge(win[0], win[1], px, py) / area};
      double pw[3], sw = 0;
      for (int i = 0; i < 3; i++)
         sw += pw[i] = b[i] / pos[i][3];
      for (int i = 0; i < 3; i++)
         pw[i] /= sw;
      for (unsigned i = 0; i < fs.args.size(); i++) {
         const ArgInfo &ai = fs.args[i];
         double v[4] = {0, 0, 0, 0};
         if (ai.kind == "air.position") {
            v[0] = px;
            v[1] = py;
            v[2] = b[0] * win[0][2] + b[1] * win[1][2] + b[2] * win[2][2];
            v[3] = b[0] / pos[0][3] + b[1] / pos[1][3] + b[2] / pos[2][3]; // 1/w
            put(fa[l][i], ai.ty, v);
         } else if (ai.kind == "air.fragment_input") {
            Vary &vv = vary[ai.name];
            if (ai.interp == "flat") {
               // provoking vertex 0 (Metal; the emitter sets PROVOKING_VTX_LAST = 0)
               double x0[4];
               get(vv.v[0], vv.ty, x0);
               if (vv.ty->getScalarType()->isIntegerTy())
                  fa[l][i] = vv.v[0];
               else
                  put(fa[l][i], ai.ty, x0);
               continue;
            }
            const double *wt = ai.interp == "no_perspective" ? b : pw;
            double vx[3][4];
            for (int k = 0; k < 3; k++)
               get(vv.v[k], vv.ty, vx[k]);
            for (int c = 0; c < 4; c++) {
               float pt = sweep_pert[ai.ty->getScalarType()->isHalfTy() ? 1 : 0];
               if (g_var_alt && (c & 1)) // the odd components the other way (1 - ulp for 1 + ulp)
                  pt = 2.0f - pt;
               v[c] = (float)(wt[0] * vx[0][c] + wt[1] * vx[1][c] + wt[2] * vx[2][c]) * pt;
            }
            put(fa[l][i], ai.ty, v);
            if (((g_tracing && x == g_trace_x && y == g_trace_y) || g_dumpin) && sweep_pert[0] == 1.0f)
               printf("trace input %d %d %s %.9g %.9g %.9g %.9g\n", x, y, ai.name.c_str(), v[0], v[1], v[2], v[3]);
         } else if (ai.kind == "air.render_target") {
            uint32_t p = x < W && y < H ? init_px(ai.loc, x, y) : 0;
            for (int c = 0; c < 4; c++)
               v[c] = (double)((float)((p >> (8 * c)) & 0xff) / 255.0f);
            if (double q = emuv("fbq", 0)) /* emulation: fb fetch unorm8 -> float in fixed point */
               for (int c = 0; c < 4; c++)
                  v[c] = quant(v[c], q, emu("fbqfloor"));
            put(fa[l][i], ai.ty, v);
         } else if (ai.kind != "air.buffer" && ai.kind != "air.texture" && ai.kind != "air.sampler") {
            skip("fragment argument kind " + ai.kind);
         }
      }
   };
   // one quad, all four lanes, until the derivative inputs are stable
   auto run_quad = [&](int qx0, int qy0, bool fine, uint32_t out[4][SE_MAXRT], bool nan[4]) -> bool {
      g_fine = fine;
      g_prev.clear();
      g_diverged = false;
      for (int l = 0; l < 4; l++)
         g_amb[l] = false;
      for (int pass = 0; pass < 8; pass++) {
         g_cur.clear();
         for (int l = 0; l < 4; l++) {
            g_lane = l;
            g_seq = 0;
            setup_lane(l, qx0 + (l & 1), qy0 + (l >> 1));
            run_fs(fa[l].data(), fr[l].data());
         }
         bool stable = g_cur.size() == g_prev.size();
         for (size_t s = 0; stable && s < g_cur.size(); s++) {
            for (int l = 0; l < 4; l++)
               if (!g_cur[s].set[l] || !g_prev[s].set[l] || memcmp(g_cur[s].v[l], g_prev[s].v[l], sizeof g_cur[s].v[l]))
                  stable = false;
         }
         if (g_cur.empty() || stable) {
            for (int l = 0; l < 4; l++) {
               nan[l] = false;
               for (int r = 0; r < sc.nrt; r++) {
                  if (rt_out[r] < 0) {
                     out[l][r] = 0;
                     continue;
                  }
                  double c[4];
                  get(fr[l][rt_out[r]], fs.outs[rt_out[r]].ty, c);
                  for (unsigned k = 0; k < nelem(fs.outs[rt_out[r]].ty); k++)
                     if (std::isnan(c[k]))
                        nan[l] = true;
                  out[l][r] = (uint32_t)unorm8(c[0]) | (uint32_t)unorm8(c[1]) << 8 | (uint32_t)unorm8(c[2]) << 16 |
                              (uint32_t)unorm8(c[3]) << 24;
               }
            }
            return !g_diverged;
         }
         g_prev = g_cur;
      }
      return false;
   };
   auto maxdiff = [](uint32_t a, uint32_t b, uint32_t cm) {
      int m = 0;
      for (int c = 0; c < 4; c++)
         if (cm >> c & 1) {
            int d = abs((int)((a >> (8 * c)) & 0xff) - (int)((b >> (8 * c)) & 0xff));
            m = d > m ? d : m;
         }
      return m;
   };
   const double edge_eps = 1.0 / 64;
   for (int qy = 0; qy < H; qy += 2)
      for (int qx = 0; qx < W; qx += 2) {
         int cls[4]; // 0 outside, 1 inside, 2 near an edge
         bool any = false;
         for (int l = 0; l < 4; l++) {
            double px = qx + (l & 1) + 0.5, py = qy + (l >> 1) + 0.5;
            double e[3] = {edge(win[1], win[2], px, py), edge(win[2], win[0], px, py), edge(win[0], win[1], px, py)};
            const double *vtx[3][2] = {{win[1], win[2]}, {win[2], win[0]}, {win[0], win[1]}};
            bool near = false;
            for (int k = 0; k < 3; k++) {
               double len = hypot(vtx[k][1][0] - vtx[k][0][0], vtx[k][1][1] - vtx[k][0][1]);
               if (fabs(e[k]) / len < edge_eps)
                  near = true;
               if (e[k] == 0)
                  g_exact_edges++;
            }
            bool in = area > 0 ? (e[0] > 0 && e[1] > 0 && e[2] > 0) : (e[0] < 0 && e[1] < 0 && e[2] < 0);
            cls[l] = near ? 2 : in ? 1 : 0;
            any |= cls[l] != 0;
         }
         if (!any)
            continue;
         uint32_t oc[4][SE_MAXRT], of[4][SE_MAXRT];
         bool nanc[4], nanf[4];
         if (double u = emuv("varulp", 0)) // emulation: divisions / transcendentals / varyings off by u ulp
            sweep_pert[0] = 1.0f + (float)u * ldexpf(1.0f, -20), sweep_pert[1] = 1.0f + (float)u * ldexpf(1.0f, -10);
         bool okc = run_quad(qx, qy, false, oc, nanc);
         sweep_pert[0] = sweep_pert[1] = 1.0f;
         bool amb[4];
         for (int l = 0; l < 4; l++)
            amb[l] = g_amb[l];
         bool okf = true, deriv = !g_cur.empty();
         if (deriv) {
            okf = run_quad(qx, qy, true, of, nanf);
            for (int l = 0; l < 4; l++)
               amb[l] |= g_amb[l];
         }
         // precision: every division / transcendental result scaled by 1 +- one ulp (half 2^-10,
         // float 2^-20); the pixel is don't care where that moves it by more than the tolerance
         int prec[4] = {0, 0, 0, 0};
         if (!g_no_perturb)
            for (int run = 0; run < 4; run++) {
               int sgn = run & 1 ? 1 : -1;
               g_var_alt = run >= 2;
               uint32_t op[4][SE_MAXRT];
               bool nanp[4];
               sweep_pert[0] = 1.0f + sgn * ldexpf(1.0f, -20), sweep_pert[1] = 1.0f + sgn * ldexpf(1.0f, -10);
               g_lin_pert = sgn * (1.0f / 512); // half an 8-bit step on bilinear results
               run_quad(qx, qy, false, op, nanp);
               sweep_pert[0] = sweep_pert[1] = 1.0f;
               g_lin_pert = 0;
               g_var_alt = false;
               for (int l = 0; l < 4; l++)
                  for (int r = 0; r < sc.nrt; r++)
                     if (maxdiff(oc[l][r], op[l][r], chanmask[r]) > sc.tol)
                        prec[l] = 1;
            }
         for (int l = 0; l < 4; l++) {
            int x = qx + (l & 1), y = qy + (l >> 1);
            if (x >= W || y >= H || cls[l] == 0)
               continue;
            size_t i = (size_t)y * W + x;
            int m = cls[l];
            if (m == 2)
               edge_px++;
            if (m == 1 && (nanc[l] || (deriv && nanf[l]))) {
               m = 2;
               nan_px++;
            }
            if (m == 1 && amb[l]) {
               m = 2;
               amb_px++;
            }
            if (m == 1 && (!okc || !okf)) {
               m = 2;
               div_px++;
            }
            if (m == 1 && prec[l]) {
               m = 2;
               prec_px++;
            }
            if (m == 1 && deriv)
               for (int r = 0; r < sc.nrt; r++)
                  if (maxdiff(oc[l][r], of[l][r], chanmask[r]) > sc.tol) {
                     m = 2;
                     mode_px++;
                     break;
                  }
            mask[i] = (uint8_t)m;
            for (int r = 0; r < sc.nrt; r++)
               raw[r][i] = oc[l][r];
            if (m == 1) {
               covered++;
               for (int r = 0; r < sc.nrt; r++) {
                  uint32_t bm = 0;
                  for (int c = 0; c < 4; c++)
                     if (chanmask[r] >> c & 1)
                        bm |= 0xffu << (8 * c);
                  img[r][i] = (img[r][i] & ~bm) | (oc[l][r] & bm);
               }
            } else {
               dontcare++;
            }
         }
      }
   printf("%s: %u covered, %u don't care (edge %u, texel boundary %u, NaN %u, precision %u, derivative mode %u, "
          "divergent %u), %u samples (%u ambiguous), linear %d, derivatives %d\n",
          sc.name.c_str(), covered, dontcare, edge_px, amb_px, nan_px, prec_px, mode_px, div_px, g_samples,
          g_ambiguous_samples, g_linear_used, g_deriv_used);
   if (const char *pv = getenv("SWEEPREF_PIX")) { // "x,y;x,y": expected values (any mask)
      std::string sp = pv;
      for (size_t a = 0; a < sp.size();) {
         size_t e = sp.find(';', a);
         std::string one = sp.substr(a, e == std::string::npos ? std::string::npos : e - a);
         int x, y;
         if (sscanf(one.c_str(), "%d,%d", &x, &y) == 2 && x >= 0 && y >= 0 && x < W && y < H)
            for (int r = 0; r < sc.nrt; r++)
               printf("pix rt %d x %d y %d mask %d expected %#x\n", r, x, y, mask[(size_t)y * W + x],
                      mask[(size_t)y * W + x] ? raw[r][(size_t)y * W + x] : img[r][(size_t)y * W + x]);
         if (e == std::string::npos)
            break;
         a = e + 1;
      }
   }
   if (covered < 16)
      skip("only " + std::to_string(covered) + " comparable pixels");
   // flat result? (still a valid test, but worth knowing)
   std::set<uint32_t> distinct;
   for (size_t i = 0; i < mask.size(); i++)
      if (mask[i] == 1)
         distinct.insert(img[0][i]);
   printf("%s: %zu distinct colours in color(0)\n", sc.name.c_str(), distinct.size());
   static const char ramp[] = " .:-=+*#%@";
   for (int y = 0; y < H; y++) {
      std::string l;
      for (int x = 0; x < W; x++) {
         size_t i = (size_t)y * W + x;
         uint32_t p = img[0][i];
         if (mask[i] == 0) {
            l += '_';
            continue;
         }
         if (mask[i] == 2) {
            l += '?';
            continue;
         }
         unsigned lum = ((p & 0xff) * 3 + ((p >> 8) & 0xff) * 6 + ((p >> 16) & 0xff)) / 10;
         l += ramp[lum * 9 / 255];
      }
      printf("|%s|\n", l.c_str());
   }

   // ---- GPU side
   std::ifstream cf(argv[1], std::ios::binary);
   if (!cf)
      die(std::string("cannot read ") + argv[1]);
   std::vector<uint8_t> cbytes((std::istreambuf_iterator<char>(cf)), std::istreambuf_iterator<char>());
   std::vector<uint64_t> cache((cbytes.size() + 7) / 8);
   memcpy(cache.data(), cbytes.data(), cbytes.size());
   se_scene ss;
   memset(&ss, 0, sizeof ss);
   ss.vs_lib = sc.vs_lib.c_str(), ss.vs_fn = sc.vs_fn.c_str(), ss.fs_lib = sc.fs_lib.c_str(),
   ss.fs_fn = sc.fs_fn.c_str();
   ss.W = W, ss.H = H, ss.nrt = sc.nrt;
   memcpy(ss.vp, sc.vp, sizeof ss.vp);
   ss.stride = sc.stride, ss.nvert = sc.nvert, ss.vbuf = sc.vbuf.data(), ss.vbuf_size = (uint32_t)sc.vbuf.size();
   for (auto &a : sc.attrs) {
      if (a.first < 0 || a.first >= 31)
         die("attribute location");
      ss.attr_fmt[a.first] = a.second.first;
      ss.attr_off[a.first] = a.second.second;
   }
   for (int st = 0; st < 2; st++) {
      for (auto &b : sc.bufs[st])
         ss.st[st].buf[b.first] = {1, (uint32_t)b.second.size(), b.second.data()};
      for (auto &t : sc.tex[st])
         ss.st[st].tex[t.first] = {1, (uint32_t)t.second.fmt, (uint32_t)t.second.w, (uint32_t)t.second.h,
                                   t.second.data.data()};
      for (auto &s : sc.smp[st])
         if (s.first < 16)
            ss.st[st].smp[s.first] = s.second.s;
   }
   ss.mesa = sc.diag_mesa >= 0 ? sc.diag_mesa : mesa;
   ss.compat_or = sc.diag_compat;
   ss.tex_pitch_align = sc.tex_pitch_align;
   static uint8_t mem[4 << 20];
   static se_reloc rel[4096];
   se_out o;
   memset(&o, 0, sizeof o);
   o.mem = mem, o.mem_cap = sizeof mem, o.rel = rel, o.relcap = 4096;
   if (se_build(cache.data(), cbytes.size(), &ss, &o))
      skip(std::string("emitter: ") + o.msg);
   printf("%s: stream %u dwords, %u relocations, buffer %u bytes (data %u), VS %u FS %u code dwords\n",
          sc.name.c_str(), o.ib_ndw, o.nrel, o.buf_size, o.data_end, o.vs_code_dw, o.fs_code_dw);

   // ---- record
   enum { F_FBFETCH = 1, F_DERIV = 2, F_VS_SSBO = 4, F_LINEAR = 8, F_TRANSC = 16, F_FLAT = 32, F_BRANCH = 64,
          F_LDC = 128, F_INDIRECT = 256, F_MRT = 512, F_KILL = 1024, F_VERTEX_ID = 2048 };
   uint32_t flags = 0;
   flags |= fbfetch ? F_FBFETCH : 0;
   flags |= g_deriv_used ? F_DERIV : 0;
   flags |= (o.vs_flags & (1u << 5)) ? F_VS_SSBO : 0;
   flags |= g_linear_used ? F_LINEAR : 0;
   flags |= g_transcendental.empty() ? 0 : F_TRANSC;
   for (auto &ai : fs.args)
      if (ai.kind == "air.fragment_input" && ai.interp == "flat" && !ai.unused)
         flags |= F_FLAT;
   flags |= ((o.vs_flags | o.fs_flags) & (1u << 9)) ? F_BRANCH : 0;
   flags |= ((o.vs_flags | o.fs_flags) & (1u << 10)) ? F_LDC : 0;
   flags |= (o.fs_flags & (1u << 13)) ? F_INDIRECT : 0;
   flags |= nrt_written > 1 ? F_MRT : 0;
   flags |= (o.fs_flags & (1u << 3)) ? F_KILL : 0;
   for (auto &ai : vs.args)
      if (ai.kind == "air.vertex_id")
         flags |= F_VERTEX_ID;

   Rec R;
   R.b.resize(240, 0);
   struct Chunk {
      uint32_t dst, len, src, kind; // kind 0: copy from the record at src; 1: init pattern, seed src; 2: fill src
   };
   std::vector<Chunk> chunks;
   chunks.push_back({0, o.data_end, 0, 2}); // zero everything below the render targets first
   // then the non-zero spans (64-byte granules, gaps under 256 bytes merged)
   for (uint32_t at = 0; at < o.data_end;) {
      auto zero = [&](uint32_t g) {
         for (uint32_t k = 0; k < 64; k++)
            if (o.mem[g + k])
               return false;
         return true;
      };
      if (zero(at)) {
         at += 64;
         continue;
      }
      uint32_t end = at + 64, gap = 0;
      for (uint32_t g = end; g < o.data_end && gap < 256; g += 64) {
         if (zero(g)) {
            gap += 64;
         } else {
            gap = 0;
            end = g + 64;
         }
      }
      chunks.push_back({at, end - at, R.add(o.mem + at, end - at, 16), 0});
      at = end;
   }
   for (int r = 0; r < sc.nrt; r++)
      chunks.push_back({o.rt_off[r], o.rt_pitch * (uint32_t)H, sc.seed + (uint32_t)r, 1});
   uint32_t choff = R.add(chunks.data(), chunks.size() * sizeof(Chunk));
   uint32_t reloff = R.add(o.rel, o.nrel * sizeof(se_reloc));
   uint32_t expoff[SE_MAXRT] = {0};
   for (int r = 0; r < sc.nrt; r++)
      expoff[r] = R.add(img[r].data(), img[r].size() * 4);
   uint32_t maskoff = R.add(mask.data(), mask.size());
   while (R.b.size() % 16)
      R.b.push_back(0);
   R.put32(0, 0x5457534f); // 'OSWT'
   R.put32(4, (uint32_t)R.b.size());
   R.put32(8, flags);
   R.put32(12, (uint32_t)sc.tol);
   strncpy((char *)&R.b[16], sc.name.c_str(), 95);
   R.put32(112, o.buf_size);
   R.put32(116, o.ib_off);
   R.put32(120, o.ib_ndw);
   R.put32(124, sc.timeout_ms);
   R.put32(128, (uint32_t)chunks.size());
   R.put32(132, choff);
   R.put32(136, o.nrel);
   R.put32(140, reloff);
   R.put32(144, (uint32_t)sc.nrt);
   R.put32(148, (uint32_t)W);
   R.put32(152, (uint32_t)H);
   R.put32(156, o.rt_pitch);
   for (int r = 0; r < sc.nrt; r++) {
      R.put32(160 + 16 * r, o.rt_off[r]);
      R.put32(164 + 16 * r, rt_out[r] >= 0 ? chanmask[r] : 0);
      R.put32(168 + 16 * r, expoff[r]);
      R.put32(172 + 16 * r, sc.seed + (uint32_t)r);
   }
   R.put32(224, maskoff);
   R.put32(228, covered);
   R.put32(232, dontcare);
   R.put32(236, (uint32_t)distinct.size());
   FILE *of = fopen(argv[3], "wb");
   if (!of || fwrite(R.b.data(), 1, R.b.size(), of) != R.b.size())
      die(std::string("cannot write ") + argv[3]);
   fclose(of);
   printf("%s: record %zu bytes, flags %#x\n", sc.name.c_str(), R.b.size(), flags);
   return 0;
}
