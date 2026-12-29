// SPDX-License-Identifier: MIT
//
// air2ir3: proof-of-concept Metal shader compiler for the Adreno 506.
//
//   AIR bitcode (one function, from metallib.py extract)
//     -> LLVM IR in memory (upstream LLVM reads Apple's AIR bitcode)
//     -> NIR, built instruction by instruction with nir_builder (this file)
//     -> Mesa NIR optimisation + ir3_finalize_nir
//     -> ir3 for gpu id 506 (Mesa freedreno compiler)
//     -> machine code (.bin) + disassembly + a JSON reflection side file
//
//   air2ir3 [-fc ID=VAL]... [-fcdef ID]... [-o OUT.bin] [-r OUT.json] [-nir] [-ll] [-tile-fallback] FUNC.bc
//     -fc ID=VAL  set function constant ID (also marks it defined); others are 0/undefined.
//                 VAL is the bit pattern (float bits; vector element i at bit i * width)
//     -o          raw ir3 machine code      -r  JSON reflection (bindings, regs, consts)
//     -nir / -ll  dump NIR / the prepared LLVM module
//     -tile-fallback  experimental: imageblock reads become texel fetches of the render target (texture 30 - rt)
//     -no-ubo-speculate / -ubo-speculate-all  constant-buffer reads behind branches: never / always
//                 pushable to the const file (default: only for buffers also read unconditionally)
//
// Written from observation of AIR as emitted by Apple's metal compiler (see
// docs/metal-shader-path.md). No Apple code. Supported: single and multi
// block vertex / fragment / simple kernel functions using the AIR features
// listed in the doc; anything else fails loudly with "unsupported: ...".
// Proof of concept: compiles, but no output has been run on the GPU yet.

#include <llvm/ADT/StringRef.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/GetElementPtrTypeIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Metadata.h>
#include <llvm/IR/Module.h>
#include <llvm/ADT/PostOrderIterator.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IRReader/IRReader.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Support/raw_ostream.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "freedreno_dev_info.h"
#include "ir3/ir3_compiler.h"
#include "ir3/ir3_nir.h"
#include "ir3/ir3_shader.h"
#include "isa/ir3-isa.h"
#include "nir.h"
#include "nir_builder.h"
#include "nir_builtin_builder.h"

using namespace llvm;

[[noreturn]] static void
unsupported(const std::string &what)
{
   throw std::runtime_error("unsupported: " + what);
}

static nir_def *fma(nir_builder *b, nir_def *x, nir_def *y, nir_def *z);
struct Ctx;
struct Val;
static Val undef_like(Ctx &c, Type *t);

static std::string
str(const Value *v)
{
   std::string s;
   raw_string_ostream os(s);
   v->print(os);
   return s;
}

/* ---------------------------------------------------------------- values */

/* What an LLVM value turns into. Pointers are tracked symbolically: Metal
 * shaders only ever address memory relative to an argument (buffer), a
 * threadgroup global or a constant global, so a pointer is (space, binding,
 * byte offset). */
struct Val {
   enum Kind { NONE, DEF, AGG, PTR, TEX, SMP } k = NONE;
   nir_def *d = nullptr;
   std::vector<Val> agg;
   int space = 0;    /* PTR: 1 device (SSBO), 2 constant (UBO), 3 threadgroup, 4 const global */
   int binding = 0;  /* PTR: buffer index; TEX/SMP: texture/sampler index */
   nir_def *off = nullptr;
   const GlobalVariable *gv = nullptr;
};

struct ArgInfo {
   std::string kind; /* air.buffer, air.texture, air.vertex_input, ... */
   std::map<std::string, long> ints;
   std::set<std::string> flags;
   std::vector<std::string> strs;
   std::string name, type_name;
};

/* Parse one AIR argument/output descriptor: !{[i32 argno,] !"air.kind", ...}.
 * Strings that are followed by integer operands get those recorded. */
static ArgInfo
parse_arg_md(const MDNode *n, bool has_index)
{
   ArgInfo a;
   unsigned i = has_index ? 1 : 0;
   std::string last;
   for (; i < n->getNumOperands(); i++) {
      const Metadata *op = n->getOperand(i).get();
      if (auto *s = dyn_cast_or_null<MDString>(op)) {
         std::string v = s->getString().str();
         if (a.kind.empty()) {
            a.kind = v;
         } else if (last == "air.arg_name") {
            a.name = v;
         } else if (last == "air.arg_type_name") {
            a.type_name = v;
         } else {
            a.flags.insert(v);
            a.strs.push_back(v);
         }
         last = v;
      } else if (auto *c = dyn_cast_or_null<ConstantAsMetadata>(op)) {
         if (auto *ci = dyn_cast<ConstantInt>(c->getValue())) {
            std::string key = last;
            if (a.ints.count(key))
               key += "+";
            a.ints[key] = ci->getSExtValue();
         }
      }
   }
   return a;
}

/* ------------------------------------------------------------- compiler */

struct Ctx {
   Module *mod = nullptr;
   const DataLayout *dl = nullptr;
   Function *fn = nullptr;
   mesa_shader_stage stage = MESA_SHADER_NONE;
   nir_builder b;
   nir_function_impl *impl = nullptr;
   std::map<const Value *, Val> vals;
   std::map<const BasicBlock *, nir_block *> blocks;
   std::map<const PHINode *, nir_variable *> phis;
   std::vector<ArgInfo> outs;            /* return value layout */
   std::vector<nir_variable *> out_vars; /* parallel to outs */
   std::map<std::string, uint32_t> fc_vals; /* function constant id -> value bits (docs/metal-shader-cache.md 3.4) */
   std::set<int> fc_defined;
   std::map<const GlobalVariable *, int> const_samplers;
   std::map<const GlobalVariable *, nir_variable *> privates;
   std::map<const GlobalVariable *, unsigned> shared_off;
   unsigned shared_size = 0;
   bool dump_ll = false;
   std::map<unsigned, int> out_pred; /* output index -> 0/1 after specialisation */
   std::map<std::string, int> varying_slot; /* user(generated) name -> VARn */
   int fb_fetch_tex = -1;
   bool tile_fallback = false;         /* -tile-fallback: imageblock = render target read as texture */
   int ubo_speculate = 1;              /* 0 -no-ubo-speculate, 1 buffers read unconditionally, 2 -ubo-speculate-all */
   std::map<long, int> imageblock_rt;  /* implicit imageblock member offset -> render target */
   std::string json; /* reflection */
   unsigned max_ubo = 0, max_ssbo = 0;
   bool any_ssbo = false;
};

static void
jadd(Ctx &c, const std::string &s)
{
   if (!c.json.empty())
      c.json += ",\n";
   c.json += "  " + s;
}

static int
varying_index(Ctx &c, const std::string &user)
{
   auto it = c.varying_slot.find(user);
   if (it != c.varying_slot.end())
      return it->second;
   int n = c.varying_slot.size();
   c.varying_slot[user] = n;
   return n;
}

/* GLSL type matching an LLVM first-class value type */
static const glsl_type *
glsl_of(Type *t)
{
   unsigned n = 1;
   if (auto *vt = dyn_cast<FixedVectorType>(t)) {
      n = vt->getNumElements();
      t = vt->getElementType();
   }
   glsl_base_type bt;
   if (t->isFloatTy())
      bt = GLSL_TYPE_FLOAT;
   else if (t->isHalfTy())
      bt = GLSL_TYPE_FLOAT16;
   else if (t->isIntegerTy(1))
      bt = GLSL_TYPE_BOOL;
   else if (t->isIntegerTy(8))
      bt = GLSL_TYPE_UINT8;
   else if (t->isIntegerTy(16))
      bt = GLSL_TYPE_UINT16;
   else if (t->isIntegerTy(32))
      bt = GLSL_TYPE_UINT;
   else if (t->isIntegerTy(64))
      bt = GLSL_TYPE_UINT64;
   else {
      std::string ts;
      raw_string_ostream os(ts);
      t->print(os);
      unsupported("type for variable: " + ts);
   }
   return glsl_vector_type(bt, n);
}

static unsigned
ncomp(Type *t)
{
   if (auto *vt = dyn_cast<FixedVectorType>(t))
      return vt->getNumElements();
   return 1;
}

static unsigned
bits(Type *t)
{
   return t->getScalarSizeInBits();
}

/* Function-constant values are given (-fc ID=VAL) as the constant's bit pattern, the
 * encoding of the cache's fc digest (docs/metal-shader-cache.md 3.4): bool 0/1, integers
 * zero-extended, float/half bits, vector element i at bit i * element width (uchar3
 * fc_color_opcodes 0x060105 = {5, 1, 6}). Lane I of type T from that pattern. */
static uint64_t
fc_lane_bits(Type *t, uint32_t val, unsigned i)
{
   unsigned w = bits(t), n = ncomp(t);
   if (n > 1 && n * w > 32)
      unsupported("vector function constant wider than 32 bits");
   uint64_t mask = w >= 64 ? ~0ull : (1ull << w) - 1;
   return ((uint64_t)val >> (i * w)) & mask;
}

static nir_def *imm_const(Ctx &c, const Constant *k, Type *t);

static Val
const_val(Ctx &c, const Constant *k)
{
   Type *t = k->getType();
   Val v;
   if (t->isStructTy() || t->isArrayTy()) {
      v.k = Val::AGG;
      unsigned n = t->isStructTy() ? t->getStructNumElements() : t->getArrayNumElements();
      for (unsigned i = 0; i < n; i++)
         v.agg.push_back(const_val(c, k->getAggregateElement(i)));
      return v;
   }
   if (t->isPointerTy()) {
      if (auto *gv = dyn_cast<GlobalVariable>(k)) {
         if (c.const_samplers.count(gv)) {
            v.k = Val::SMP;
            v.binding = c.const_samplers[gv];
            return v;
         }
         v.k = Val::PTR;
         v.gv = gv;
         if (gv->getAddressSpace() == 3) {
            /* threadgroup memory: lay globals out one after another */
            if (!c.shared_off.count(gv)) {
               unsigned al = std::max<unsigned>(16, gv->getAlign() ? gv->getAlign()->value() : 16);
               c.shared_size = (c.shared_size + al - 1) & ~(al - 1);
               c.shared_off[gv] = c.shared_size;
               c.shared_size += c.dl->getTypeAllocSize(gv->getValueType());
            }
            v.space = 3;
            v.off = nir_imm_int(&c.b, c.shared_off[gv]);
            return v;
         }
         v.space = 4;
         v.off = nir_imm_int(&c.b, 0);
         return v;
      }
      if (isa<ConstantPointerNull>(k) || isa<UndefValue>(k)) {
         /* null pointer / texture handle (optional resource compiled out by a
          * function constant; still referenced from dead-at-runtime code) */
         v.k = Val::PTR;
         v.space = 0;
         v.binding = -1;
         v.off = nir_imm_int(&c.b, 0);
         return v;
      }
      unsupported("constant pointer " + str(k));
   }
   v.k = Val::DEF;
   v.d = imm_const(c, k, t);
   return v;
}

static nir_def *
imm_scalar(Ctx &c, const Constant *k, Type *et)
{
   unsigned bs = bits(et);
   if (!k || isa<UndefValue>(k))
      return et->isFloatingPointTy() ? nir_imm_floatN_t(&c.b, 0.0, bs) : nir_imm_intN_t(&c.b, 0, bs);
   if (auto *f = dyn_cast<ConstantFP>(k))
      return nir_imm_floatN_t(&c.b, f->getValueAPF().convertToDouble(), bs);
   if (auto *ci = dyn_cast<ConstantInt>(k)) {
      if (bs == 1)
         return nir_imm_bool(&c.b, ci->isOne());
      return nir_imm_intN_t(&c.b, ci->getZExtValue(), bs);
   }
   if (isa<ConstantAggregateZero>(k) || isa<ConstantPointerNull>(k))
      return et->isFloatingPointTy() ? nir_imm_floatN_t(&c.b, 0.0, bs) : nir_imm_intN_t(&c.b, 0, bs);
   unsupported("constant " + str(k));
}

static nir_def *
imm_const(Ctx &c, const Constant *k, Type *t)
{
   if (!t->isVectorTy())
      return imm_scalar(c, k, t);
   unsigned n = ncomp(t);
   Type *et = t->getScalarType();
   nir_def *comps[NIR_MAX_VEC_COMPONENTS];
   for (unsigned i = 0; i < n; i++)
      comps[i] = imm_scalar(c, isa<UndefValue>(k) ? nullptr : k->getAggregateElement(i), et);
   return nir_vec(&c.b, comps, n);
}

static Val &
get(Ctx &c, const Value *v)
{
   auto it = c.vals.find(v);
   if (it != c.vals.end())
      return it->second;
   if (auto *k = dyn_cast<Constant>(v)) {
      /* constants are materialised at the use site; NIR CSE merges them */
      static Val tmp;
      tmp = const_val(c, k);
      return tmp;
   }
   unsupported("value used before definition: " + str(v));
}

static nir_def *
def(Ctx &c, const Value *v)
{
   Val &x = get(c, v);
   if (x.k != Val::DEF)
      unsupported("expected a plain value: " + str(v));
   return x.d;
}

static void
set(Ctx &c, const Value *v, nir_def *d)
{
   Val x;
   x.k = Val::DEF;
   x.d = d;
   c.vals[v] = x;
}

/* Convert between float bit sizes / types for IO at the variable boundary */
static nir_def *
to_bits(nir_builder *b, nir_def *d, Type *want)
{
   unsigned bs = bits(want);
   if (d->bit_size == bs)
      return d;
   if (want->getScalarType()->isFloatingPointTy())
      return nir_f2fN(b, d, bs);
   return nir_u2uN(b, d, bs);
}

/* ------------------------------------------------------------ entry/IO */

static nir_variable *
make_var(Ctx &c, nir_variable_mode mode, unsigned slot, Type *t, const std::string &name)
{
   /* IO variables use 32-bit types; 16-bit AIR values are converted */
   const glsl_type *g = glsl_of(t);
   if (glsl_get_base_type(g) == GLSL_TYPE_FLOAT16)
      g = glsl_vector_type(GLSL_TYPE_FLOAT, glsl_get_vector_elements(g));
   if (glsl_get_base_type(g) == GLSL_TYPE_UINT16 || glsl_get_base_type(g) == GLSL_TYPE_UINT8 ||
       glsl_get_base_type(g) == GLSL_TYPE_BOOL)
      g = glsl_vector_type(GLSL_TYPE_UINT, glsl_get_vector_elements(g));
   nir_variable *v = nir_create_variable_with_location(c.b.shader, mode, slot, g);
   v->name = ralloc_strdup(c.b.shader, name.c_str());
   return v;
}

static nir_def *
fit_comps(nir_builder *b, nir_def *d, unsigned n)
{
   if (d->num_components == n)
      return d;
   if (d->num_components > n)
      return nir_trim_vector(b, d, n);
   return nir_pad_vector_imm_int(b, d, 0, n);
}

static void
setup_args(Ctx &c, const MDNode *args)
{
   nir_builder *b = &c.b;
   for (unsigned ai = 0; ai < args->getNumOperands(); ai++) {
      auto *n = cast<MDNode>(args->getOperand(ai));
      unsigned argno = cast<ConstantInt>(cast<ConstantAsMetadata>(n->getOperand(0))->getValue())->getZExtValue();
      ArgInfo a = parse_arg_md(n, true);
      if (a.kind == "air.function_constant") {
         a.kind = a.strs.at(0);
         a.strs.erase(a.strs.begin());
      }
      Argument *arg = c.fn->getArg(argno);
      Type *t = arg->getType();
      Val v;
      std::string j = "{\"arg\":" + std::to_string(argno) + ",\"kind\":\"" + a.kind + "\",\"name\":\"" + a.name + "\",\"type\":\"" + a.type_name + "\"";
      if (a.kind == "air.buffer") {
         int as = a.ints.count("air.address_space") ? a.ints["air.address_space"] : 1;
         v.k = Val::PTR;
         v.binding = a.ints["air.location_index"];
         v.space = (as == 2) ? 2 : (as == 3 ? 3 : 1);
         v.off = nir_imm_int(b, 0);
         if (v.space == 2)
            c.max_ubo = std::max(c.max_ubo, (unsigned)v.binding + 1);
         else if (v.space == 1) {
            c.max_ssbo = std::max(c.max_ssbo, (unsigned)v.binding + 1);
            c.any_ssbo = true;
         }
         j += ",\"index\":" + std::to_string(v.binding) + ",\"as\":" + std::to_string(as) +
              (v.space == 2 ? ",\"maps_to\":\"ubo\"" : ",\"maps_to\":\"ssbo\"");
         if (a.ints.count("air.buffer_size"))
            j += ",\"buffer_size\":" + std::to_string(a.ints["air.buffer_size"]);
         if (a.ints.count("air.arg_type_size"))
            j += ",\"type_size\":" + std::to_string(a.ints["air.arg_type_size"]);
         if (a.flags.count("air.read_write"))
            j += ",\"access\":\"read_write\"";
      } else if (a.kind == "air.texture" && (a.flags.count("air.write") || a.flags.count("air.read_write"))) {
         /* writable textures become ir3 images (own binding namespace) */
         v.k = Val::TEX;
         v.binding = a.ints["air.location_index"];
         v.space = 1; /* marks image */
         BITSET_SET(b->shader->info.images_used, v.binding);
         b->shader->info.num_images = std::max<unsigned>(b->shader->info.num_images, v.binding + 1);
         j += ",\"image\":" + std::to_string(v.binding);
      } else if (a.kind == "air.texture") {
         v.k = Val::TEX;
         v.binding = a.ints["air.location_index"];
         BITSET_SET(b->shader->info.textures_used, v.binding);
         b->shader->info.num_textures = std::max<unsigned>(b->shader->info.num_textures, v.binding + 1);
         j += ",\"index\":" + std::to_string(v.binding);
         if (a.ints.count("air.raster_order_group"))
            j += ",\"raster_order_group\":" + std::to_string(a.ints["air.raster_order_group"]);
      } else if (a.kind == "air.sampler") {
         v.k = Val::SMP;
         v.binding = a.ints["air.location_index"];
         BITSET_SET(b->shader->info.samplers_used, v.binding);
         j += ",\"index\":" + std::to_string(v.binding);
      } else if (a.kind == "air.vertex_input") {
         int loc = a.ints["air.location_index"];
         nir_variable *var = make_var(c, nir_var_shader_in, VERT_ATTRIB_GENERIC0 + loc, t, a.name);
         v.k = Val::DEF;
         v.d = to_bits(b, fit_comps(b, nir_load_var(b, var), ncomp(t)), t);
         j += ",\"attribute\":" + std::to_string(loc);
      } else if (a.kind == "air.fragment_input") {
         std::string user = a.strs.empty() ? a.name : a.strs[0];
         int idx = varying_index(c, user);
         nir_variable *var = make_var(c, nir_var_shader_in, VARYING_SLOT_VAR0 + idx, t, a.name);
         if (a.flags.count("air.flat"))
            var->data.interpolation = INTERP_MODE_FLAT;
         else if (a.flags.count("air.no_perspective"))
            var->data.interpolation = INTERP_MODE_NOPERSPECTIVE;
         else
            var->data.interpolation = INTERP_MODE_SMOOTH;
         var->data.centroid = a.flags.count("air.centroid");
         var->data.sample = a.flags.count("air.sample");
         v.k = Val::DEF;
         v.d = to_bits(b, fit_comps(b, nir_load_var(b, var), ncomp(t)), t);
         j += ",\"varying\":\"" + user + "\",\"slot\":\"VAR" + std::to_string(idx) + "\"";
         j += std::string(",\"interp\":\"") +
              (a.flags.count("air.flat") ? "flat" : a.flags.count("air.no_perspective") ? "no_perspective" : "perspective") +
              "\",\"sampling\":\"" +
              (a.flags.count("air.centroid") ? "centroid" : a.flags.count("air.sample") ? "sample" : "center") + "\"";
      } else if (a.kind == "air.position" && c.stage == MESA_SHADER_FRAGMENT) {
         v.k = Val::DEF;
         v.d = to_bits(b, nir_load_frag_coord(b), t);
      } else if (a.kind == "air.front_facing") {
         v.k = Val::DEF;
         v.d = nir_load_front_face(b, 1);
         if (bits(t) != 1)
            v.d = nir_b2iN(b, v.d, bits(t));
      } else if (a.kind == "air.point_coord") {
         nir_variable *var = make_var(c, nir_var_shader_in, VARYING_SLOT_PNTC, t, "pntc");
         v.k = Val::DEF;
         v.d = to_bits(b, fit_comps(b, nir_load_var(b, var), ncomp(t)), t);
      } else if (a.kind == "air.render_target") {
         /* framebuffer fetch (programmable blending). The A5xx has no
          * shader-visible tile memory read in ir3 today; read the bound render
          * target as a texture at the fragment position instead (the driver
          * must make that legal: sysmem rendering / copy, see doc). */
         int rt = a.ints["air.render_target"];
         int texi = 30 - rt;
         /* several [[color(n)]] inputs: keep the highest slot (lowest n), so
          * fb_fetch_tex + 1 covers every slot read (the emitter sizes the
          * texture state with it) */
         c.fb_fetch_tex = std::max(c.fb_fetch_tex, texi);
         BITSET_SET(b->shader->info.textures_used, texi);
         b->shader->info.num_textures = std::max<unsigned>(b->shader->info.num_textures, texi + 1);
         nir_def *fc = nir_f2i32(b, nir_trim_vector(b, nir_load_frag_coord(b), 2));
         nir_tex_instr *tex = nir_tex_instr_create(b->shader, 2);
         tex->op = nir_texop_txf;
         tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
         tex->dest_type = nir_type_float32;
         tex->coord_components = 2;
         tex->texture_index = texi;
         tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, fc);
         tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(b, 0));
         nir_def_init(&tex->instr, &tex->def, 4, 32);
         nir_builder_instr_insert(b, &tex->instr);
         v.k = Val::DEF;
         v.d = to_bits(b, fit_comps(b, &tex->def, ncomp(t)), t);
         j += ",\"fb_fetch_texture\":" + std::to_string(texi);
      } else if (a.kind == "air.imageblock" && c.tile_fallback) {
         /* Experimental fallback for tile shaders on a GPU without tile memory:
          * the implicit imageblock of a tile dispatch covering the whole render
          * target is the render target itself, read as texture 30 - rt (as for
          * framebuffer fetch). thread_position_in_threadgroup must then equal
          * the position in the grid (one "tile" = the whole target). */
         const MDNode *n = cast<MDNode>(args->getOperand(ai));
         for (unsigned k = 0; k + 1 < n->getNumOperands(); k++) {
            auto *ms = dyn_cast<MDString>(n->getOperand(k));
            if (!ms || ms->getString() != "air.struct_type_info")
               continue;
            auto *st = cast<MDNode>(n->getOperand(k + 1));
            /* groups of (i32 offset, i32 size, i32 ?, type, name, !"air.render_target", i32 rt) */
            for (unsigned m = 5; m + 1 < st->getNumOperands(); m++) {
               auto *tag = dyn_cast<MDString>(st->getOperand(m));
               if (!tag || tag->getString() != "air.render_target")
                  continue;
               long off = cast<ConstantInt>(cast<ConstantAsMetadata>(st->getOperand(m - 5))->getValue())->getSExtValue();
               long rt = cast<ConstantInt>(cast<ConstantAsMetadata>(st->getOperand(m + 1))->getValue())->getSExtValue();
               c.imageblock_rt[off] = (int)rt;
            }
         }
         if (c.imageblock_rt.empty())
            unsupported("imageblock without render-target members");
         v.k = Val::NONE;
         j += ",\"imageblock_fallback\":true";
      } else if (a.kind == "air.vertex_id") {
         /* Metal: vertexStart + i, or index + baseVertex. The A5xx vertex id
          * register is zero-based (Mesa's vertex_id_zero_based for a3xx-a5xx):
          * add the base as ir3 driver param vtxid_base, as Mesa lowers GL's
          * gl_VertexID (nir_lower_system_values). */
         v.k = Val::DEF;
         v.d = to_bits(b, nir_iadd(b, nir_load_vertex_id_zero_base(b), nir_load_first_vertex(b)), t);
      } else if (a.kind == "air.instance_id") {
         v.k = Val::DEF;
         v.d = to_bits(b, nir_load_instance_id(b), t);
      } else if (a.kind == "air.thread_position_in_grid") {
         v.k = Val::DEF;
         v.d = to_bits(b, fit_comps(b, nir_load_global_invocation_id(b, 32), ncomp(t)), t);
      } else if (a.kind == "air.thread_position_in_threadgroup") {
         v.k = Val::DEF;
         v.d = to_bits(b, fit_comps(b, nir_load_local_invocation_id(b), ncomp(t)), t);
      } else if (a.kind == "air.threadgroup_position_in_grid") {
         v.k = Val::DEF;
         v.d = to_bits(b, fit_comps(b, nir_load_workgroup_id(b), ncomp(t)), t);
      } else if (a.kind == "air.threads_per_threadgroup") {
         v.k = Val::DEF;
         v.d = to_bits(b, fit_comps(b, nir_load_workgroup_size(b), ncomp(t)), t);
      } else if (a.kind == "air.threadgroups_per_grid") {
         v.k = Val::DEF;
         v.d = to_bits(b, fit_comps(b, nir_load_num_workgroups(b), ncomp(t)), t);
      } else if (a.kind == "air.simdgroup_index_in_threadgroup") {
         v.k = Val::DEF;
         v.d = to_bits(b, nir_load_subgroup_id(b), t);
      } else if (a.kind == "air.thread_index_in_simdgroup") {
         v.k = Val::DEF;
         v.d = to_bits(b, nir_load_subgroup_invocation(b), t);
      } else if (a.kind == "air.thread_index_in_quadgroup") {
         v.k = Val::DEF;
         v.d = to_bits(b, nir_iand_imm(b, nir_load_subgroup_invocation(b), 3), t);
      } else if (a.kind == "air.simdgroups_per_threadgroup") {
         v.k = Val::DEF;
         v.d = to_bits(b, nir_load_num_subgroups(b), t);
      } else if (a.kind == "air.thread_index_in_threadgroup") {
         v.k = Val::DEF;
         v.d = to_bits(b, nir_load_local_invocation_index(b), t);
      } else {
         unsupported("argument kind " + a.kind);
      }
      if (a.flags.count("air.arg_unused"))
         j += ",\"unused\":true";
      jadd(c, j + "}");
      c.vals[arg] = v;
   }
}

static void
setup_outputs(Ctx &c, const MDNode *outs)
{
   Type *rt = c.fn->getReturnType();
   for (unsigned i = 0; i < outs->getNumOperands(); i++) {
      ArgInfo a = parse_arg_md(cast<MDNode>(outs->getOperand(i)), false);
      Type *t = rt->isStructTy() ? rt->getStructElementType(i) : rt;
      if (a.kind == "air.function_constant") {
         /* output only exists if its function-constant predicate is true */
         a.kind = a.strs.at(0);
         a.strs.erase(a.strs.begin());
         if (!c.out_pred.count(i))
            unsupported("output predicate not found");
         jadd(c, "{\"out\":" + std::to_string(i) + ",\"kind\":\"" + a.kind + "\",\"predicated\":" +
                    (c.out_pred[i] ? "true" : "false") + "}");
         if (!c.out_pred[i]) {
            c.outs.push_back(a);
            c.out_vars.push_back(nullptr);
            continue;
         }
      }
      nir_variable *var = nullptr;
      std::string j = "{\"out\":" + std::to_string(i) + ",\"kind\":\"" + a.kind + "\"";
      if (a.kind == "air.position")
         var = make_var(c, nir_var_shader_out, VARYING_SLOT_POS, t, "pos");
      else if (a.kind == "air.point_size")
         var = make_var(c, nir_var_shader_out, VARYING_SLOT_PSIZ, t, "psiz");
      else if (a.kind == "air.vertex_output") {
         std::string user = a.strs.empty() ? a.name : a.strs[0];
         int idx = varying_index(c, user);
         var = make_var(c, nir_var_shader_out, VARYING_SLOT_VAR0 + idx, t, a.name);
         j += ",\"varying\":\"" + user + "\",\"slot\":\"VAR" + std::to_string(idx) + "\"";
      } else if (a.kind == "air.render_target") {
         int rtn = a.ints["air.render_target"];
         var = make_var(c, nir_var_shader_out, FRAG_RESULT_DATA0 + rtn, t, a.name.empty() ? "color" : a.name);
         j += ",\"rt\":" + std::to_string(rtn);
      } else if (a.kind == "air.depth")
         var = make_var(c, nir_var_shader_out, FRAG_RESULT_DEPTH, t, "depth");
      else
         unsupported("output kind " + a.kind);
      jadd(c, j + "}");
      c.outs.push_back(a);
      c.out_vars.push_back(var);
   }
}

static void
store_outputs(Ctx &c, const Value *rv)
{
   if (!rv)
      return;
   Val &v = get(c, rv);
   for (unsigned i = 0; i < c.out_vars.size(); i++) {
      if (!c.out_vars[i])
         continue;
      Val &m = (v.k == Val::AGG) ? v.agg[i] : v;
      if (m.k != Val::DEF)
         unsupported("non-value output");
      nir_variable *var = c.out_vars[i];
      nir_def *d = m.d;
      unsigned want = glsl_get_vector_elements(var->type);
      if (d->bit_size == 1)
         d = nir_b2i32(&c.b, d);
      else if (glsl_get_base_type(var->type) == GLSL_TYPE_FLOAT)
         d = nir_f2f32(&c.b, d);
      else
         d = nir_u2u32(&c.b, d);
      nir_store_var(&c.b, var, fit_comps(&c.b, d, want), (1u << want) - 1);
   }
}

/* ------------------------------------------------------------- memory */

static Val
gep(Ctx &c, const GetElementPtrInst *g)
{
   Val base = get(c, g->getPointerOperand());
   if (base.k != Val::PTR)
      unsupported("gep on non-buffer pointer " + str(g));
   nir_builder *b = &c.b;
   nir_def *off = base.off;
   for (gep_type_iterator it = gep_type_begin(g), e = gep_type_end(g); it != e; ++it) {
      const Value *idx = it.getOperand();
      if (StructType *st = it.getStructTypeOrNull()) {
         unsigned f = cast<ConstantInt>(idx)->getZExtValue();
         off = nir_iadd_imm(b, off, c.dl->getStructLayout(st)->getElementOffset(f));
      } else {
         uint64_t sz = it.getSequentialElementStride(*c.dl);
         if (auto *ci = dyn_cast<ConstantInt>(idx))
            off = nir_iadd_imm(b, off, ci->getSExtValue() * (int64_t)sz);
         else
            off = nir_iadd(b, off, nir_imul_imm(b, nir_i2i32(b, def(c, idx)), sz));
      }
   }
   Val r = base;
   r.off = off;
   return r;
}

/* byte-offset constant read from a constant global's initializer */
static nir_def *
load_const_global(Ctx &c, const Val &p, Type *t)
{
   nir_const_value *cv = nir_src_as_const_value(nir_src_for_ssa(p.off));
   if (!cv)
      unsupported("dynamic index into constant global");
   uint64_t off = cv[0].u64;
   const GlobalVariable *gv = p.gv;
   std::string name = gv->getName().str();
   /* function constants: @_Z..name.MTL_FC_INIT_<id>_<t> */
   auto pos = name.find("MTL_FC_INIT_");
   if (pos != std::string::npos) {
      int id = atoi(name.c_str() + pos + 12);
      uint32_t val = c.fc_vals.count(std::to_string(id)) ? c.fc_vals[std::to_string(id)] : 0;
      jadd(c, "{\"function_constant\":" + std::to_string(id) + ",\"value\":" + std::to_string(val) + "}");
      if (!t->isIntOrIntVectorTy() && !t->isFPOrFPVectorTy())
         unsupported("function constant of a non-scalar, non-vector type");
      nir_def *lane[NIR_MAX_VEC_COMPONENTS];
      unsigned n = ncomp(t);
      for (unsigned i = 0; i < n; i++)
         lane[i] = nir_imm_intN_t(&c.b, fc_lane_bits(t, val, i), bits(t));
      return n == 1 ? lane[0] : nir_vec(&c.b, lane, n);
   }
   if (!gv->hasInitializer())
      unsupported("load from constant global without initializer: " + name);
   /* walk the initializer to the element at byte offset `off` */
   const Constant *k = gv->getInitializer();
   Type *kt = k->getType();
   while (kt != t || off != 0) {
      if (auto *st = dyn_cast<StructType>(kt)) {
         const StructLayout *sl = c.dl->getStructLayout(st);
         unsigned f = sl->getElementContainingOffset(off);
         off -= sl->getElementOffset(f);
         k = k->getAggregateElement(f);
         kt = st->getElementType(f);
      } else if (kt->isArrayTy()) {
         uint64_t es = c.dl->getTypeAllocSize(kt->getArrayElementType());
         k = k->getAggregateElement(off / es);
         off %= es;
         kt = kt->getArrayElementType();
      } else if (kt == t || (kt->isIntegerTy() && t->isIntegerTy() && off == 0)) {
         break;
      } else {
         unsupported("constant global layout for " + name);
      }
   }
   return imm_const(c, k, t);
}

static nir_def *
load_dwords(Ctx &c, const Val &p, unsigned n, nir_def *off, unsigned align)
{
   nir_builder *b = &c.b;
   if (p.space == 2) {
      _nir_load_ubo_indices ix = {};
      ix.align_mul = align;
      ix.range = ~0u;
      return _nir_build_load_ubo(b, n, 32, nir_imm_int(b, p.binding), off, ix);
   }
   if (p.space == 1) {
      _nir_load_ssbo_indices ix = {};
      ix.align_mul = align;
      return _nir_build_load_ssbo(b, n, 32, nir_imm_int(b, p.binding), off, ix);
   }
   if (p.space == 3) {
      _nir_load_shared_indices ix = {};
      ix.align_mul = align;
      return _nir_build_load_shared(b, n, 32, off, ix);
   }
   unsupported("load address space");
}

/* Internal mutable globals (function-constant predicates computed by the
 * static initialiser, file-scope temporaries) become NIR function temps. */
static nir_variable *
private_global(Ctx &c, const GlobalVariable *gv, Type *t)
{
   auto it = c.privates.find(gv);
   if (it != c.privates.end())
      return it->second;
   nir_variable *v = nir_local_variable_create(c.impl, glsl_of(t), gv->getName().str().c_str());
   c.privates[gv] = v;
   return v;
}

static nir_def *
mem_load(Ctx &c, const Val &p, Type *t, unsigned align)
{
   nir_builder *b = &c.b;
   unsigned n = ncomp(t), bs = bits(t);
   if (align == 0)
      align = 4;
   if (p.space == 0)
      return imm_const(c, UndefValue::get(t), t); /* load through null: 0 */
   if (p.space == 4) {
      if (!p.gv->isConstant() && !p.gv->getName().contains("MTL_FC_INIT_")) {
         nir_const_value *cv = nir_src_as_const_value(nir_src_for_ssa(p.off));
         if (!cv || cv[0].u32 != 0)
            unsupported("indexed private global");
         return nir_load_var(b, private_global(c, p.gv, t));
      }
      return load_const_global(c, p, t);
   }
   if (bs == 32 && align >= 4)
      return load_dwords(c, p, n, p.off, align);
   if (bs == 64)
      unsupported("64-bit memory access");
   /* sub-dword or misaligned: ir3 wants 32-bit UBO/SSBO loads, so load the
    * containing dword of every component and extract the bits */
   bool is_bool = bs == 1;
   unsigned eb = is_bool ? 8 : bs;
   nir_def *comps[NIR_MAX_VEC_COMPONENTS];
   for (unsigned i = 0; i < n; i++) {
      nir_def *o = nir_iadd_imm(b, p.off, i * eb / 8);
      nir_def *dw = load_dwords(c, p, 1, nir_iand_imm(b, o, ~3u), 4);
      nir_def *sh = nir_ishl_imm(b, nir_iand_imm(b, o, 3), 3);
      nir_def *v = nir_ushr(b, dw, sh);
      if (eb < 32)
         v = nir_u2uN(b, v, eb);
      comps[i] = is_bool ? nir_ine_imm(b, v, 0) : v;
   }
   return nir_vec(b, comps, n);
}

static void
mem_store(Ctx &c, const Val &p, nir_def *v, unsigned align)
{
   nir_builder *b = &c.b;
   if (align == 0)
      align = 4;
   if (p.space == 0)
      return; /* store through null: dropped */
   if (p.space == 4) {
      if (p.gv->isConstant())
         unsupported("store to constant global");
      Type *t = p.gv->getValueType();
      nir_variable *var = private_global(c, p.gv, t);
      nir_store_var(b, var, v, (1u << v->num_components) - 1);
      return;
   }
   if (v->bit_size == 1)
      v = nir_b2i8(b, v);
   if (v->bit_size < 32 && p.space != 3)
      unsupported("sub-dword store to buffer");
   unsigned mask = (1u << v->num_components) - 1;
   switch (p.space) {
   case 1:
      {
         _nir_store_ssbo_indices ix = {};
         ix.write_mask = mask;
         ix.align_mul = align;
         _nir_build_store_ssbo(b, v, nir_imm_int(b, p.binding), p.off, ix);
      }
      break;
   case 3:
      {
         _nir_store_shared_indices ix = {};
         ix.write_mask = mask;
         ix.align_mul = align;
         _nir_build_store_shared(b, v, p.off, ix);
      }
      break;
   default:
      unsupported("store address space");
   }
}

/* ------------------------------------------------------------ air calls */

static bool
is_type_tok(const std::string &s)
{
   size_t i = 0;
   if (s.size() > 1 && s[0] == 'v' && isdigit(s[1])) {
      i = 1;
      while (i < s.size() && isdigit(s[i]))
         i++;
   }
   if (i >= s.size() || (s[i] != 'f' && s[i] != 'i' && s[i] != 'u'))
      return false;
   if (i + 1 >= s.size())
      return false;
   for (size_t k = i + 1; k < s.size(); k++)
      if (!isdigit(s[k]))
         return false;
   return true;
}

static std::vector<std::string>
split(const std::string &s, char ch)
{
   std::vector<std::string> r;
   size_t a = 0, p;
   while ((p = s.find(ch, a)) != std::string::npos) {
      r.push_back(s.substr(a, p - a));
      a = p + 1;
   }
   r.push_back(s.substr(a));
   return r;
}

/* Conversions to half (air.convert, fptrunc, [su]itofp). Metal rounds them to nearest even.
 * ir3 emits a plain f2f16 as cov with round mode 0, and ir3_cf folds that cov into the ALU
 * instruction that produced the float (a full-precision op with a half destination); either way
 * the A5xx rounds toward zero. One half ulp does not show in colour, but it does when the half's
 * bits are used: CA's edr_scale indexes its gamma LUTs with as_type<ushort>(half(x)) >> 1 and read
 * the neighbouring entry (sweep boot 102: 38 pixels off by up to 177/255; docs/metal-shader-sweep.md
 * section 13). So a conversion whose result reaches a bitcast to an integer, or a store, is
 * f2f16_rtne: cov (even), which ir3_cf does not fold. The others keep the plain f2f16: rounding
 * all of them costs 1800 issue slots over the cache and occupancy in UI shaders (the rounded-
 * corner mask: a half register more, 1024 -> 640 fibres). Integer sources go through float32
 * (exact below 2^24). */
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

static nir_def *
to_f16_rtne(nir_builder *b, nir_def *x, char sk)
{
   if (sk == 's')
      x = nir_i2f32(b, x);
   else if (sk == 'u')
      x = nir_u2f32(b, x);
   return x->bit_size == 16 ? x : nir_f2f16_rtne(b, nir_f2fN(b, x, 32));
}

static nir_def *
convert(Ctx &c, const std::vector<std::string> &tk, nir_def *x, Type *dt, bool rtne)
{
   /* air.convert.<dk>.<dt>.<sk>.<st>, k in {f,s,u} */
   nir_builder *b = &c.b;
   char dk = tk[2][0], sk = tk[4][0];
   unsigned db = bits(dt);
   if (x->bit_size == 1) {
      if (dk == 'f')
         return nir_b2fN(b, x, db);
      return nir_b2iN(b, x, db);
   }
   if (dk == 'f') {
      if (db == 16 && rtne)
         return to_f16_rtne(b, x, sk);
      if (sk == 'f')
         return nir_f2fN(b, x, db);
      if (sk == 's')
         return nir_i2fN(b, x, db);
      return nir_u2fN(b, x, db);
   }
   if (db == 1) {
      if (sk == 'f')
         return nir_fneu_imm(b, x, 0.0);
      return nir_ine_imm(b, x, 0);
   }
   if (sk == 'f')
      return dk == 's' ? nir_f2iN(b, x, db) : nir_f2uN(b, x, db);
   return sk == 's' ? nir_i2iN(b, x, db) : nir_u2uN(b, x, db);
}

static Val
tex_call(Ctx &c, const CallInst *ci, const std::string &base)
{
   nir_builder *b = &c.b;
   Val texv = get(c, ci->getArgOperand(0));
   if (texv.k == Val::PTR && texv.space == 0) {
      texv.k = Val::TEX;
      texv.binding = -1;
   }
   if (texv.k != Val::TEX)
      unsupported("texture operand is not a texture argument");
   Type *rt = ci->getType();
   Type *vt = rt->isStructTy() ? rt->getStructElementType(0) : rt;
   if (texv.binding < 0) {
      Val r = undef_like(c, rt);
      return r;
   }
   bool is3d = base.find("_3d") != std::string::npos;
   bool iscube = base.find("_cube") != std::string::npos;
   if (base.find("array") != std::string::npos || base.find("depth") != std::string::npos ||
       base.find("_1d") != std::string::npos)
      unsupported("texture type " + base);
   glsl_sampler_dim dim = is3d ? GLSL_SAMPLER_DIM_3D : (iscube ? GLSL_SAMPLER_DIM_CUBE : GLSL_SAMPLER_DIM_2D);
   unsigned cc = (is3d || iscube) ? 3 : 2;
   nir_tex_instr *tex;
   Val r;

   if (base.rfind("write_texture", 0) == 0) {
      /* (tex, uintN coord, value, uintN lod, i32 ?) -> image_store */
      if (texv.space != 1)
         unsupported("write to a non-writable texture");
      if (is3d || iscube)
         unsupported("3d/cube texture write");
      nir_def *coord = nir_pad_vector_imm_int(b, nir_u2u32(b, def(c, ci->getArgOperand(1))), 0, 4);
      nir_def *val = def(c, ci->getArgOperand(2));
      Type *et = ci->getArgOperand(2)->getType()->getScalarType();
      nir_def *data = et->isFloatingPointTy() ? nir_f2f32(b, val) : nir_u2u32(b, val);
      _nir_image_store_indices ix = {};
      ix.image_dim = GLSL_SAMPLER_DIM_2D;
      ix.format = PIPE_FORMAT_NONE;
      ix.access = ACCESS_NON_READABLE;
      ix.src_type = et->isFloatingPointTy() ? nir_type_float32 : nir_type_uint32;
      _nir_build_image_store(b, nir_imm_int(b, texv.binding), coord, nir_undef(b, 1, 32),
                             nir_pad_vector_imm_int(b, data, 0, 4), nir_u2u32(b, def(c, ci->getArgOperand(3))), ix);
      return r;
   }
   if (base.rfind("sample_texture", 0) == 0) {
      /* (tex, smp, coord, i1 ?, intN offset, i1 lod_is_level, float lod_or_bias,
       *  float min_lod_clamp, i32 ?) - see doc for how the operands were inferred */
      Val smp = get(c, ci->getArgOperand(1));
      if (smp.k != Val::SMP)
         unsupported("sampler operand");
      nir_def *coord = def(c, ci->getArgOperand(2));
      const Value *offv = ci->getArgOperand(4);
      bool has_off = !(isa<Constant>(offv) && cast<Constant>(offv)->isNullValue());
      bool level = cast<ConstantInt>(ci->getArgOperand(5))->isOne();
      const Value *lodv = ci->getArgOperand(6);
      bool zero_lod = isa<ConstantFP>(lodv) && cast<ConstantFP>(lodv)->isZero();
      const Value *minlod = ci->getArgOperand(7);
      if (!(isa<ConstantFP>(minlod) && cast<ConstantFP>(minlod)->isZero()))
         unsupported("min_lod_clamp");
      nir_texop op = level ? nir_texop_txl : (zero_lod ? nir_texop_tex : nir_texop_txb);
      if (c.stage != MESA_SHADER_FRAGMENT && op != nir_texop_txl) {
         /* implicit derivatives only exist in fragment shaders */
         op = nir_texop_txl;
         lodv = nullptr;
      }
      unsigned ns = 1 + (op != nir_texop_tex) + has_off;
      tex = nir_tex_instr_create(b->shader, ns);
      tex->op = op;
      tex->sampler_index = smp.binding;
      unsigned s = 0;
      tex->src[s++] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_f2f32(b, coord));
      if (op == nir_texop_txl)
         tex->src[s++] = nir_tex_src_for_ssa(nir_tex_src_lod, lodv ? nir_f2f32(b, def(c, lodv)) : nir_imm_float(b, 0));
      else if (op == nir_texop_txb)
         tex->src[s++] = nir_tex_src_for_ssa(nir_tex_src_bias, nir_f2f32(b, def(c, lodv)));
      if (has_off)
         tex->src[s++] = nir_tex_src_for_ssa(nir_tex_src_offset, def(c, offv));
      BITSET_SET(b->shader->info.samplers_used, smp.binding);
   } else if (base.rfind("read_texture", 0) == 0) {
      /* (tex, uintN coord, i32 lod, i32 ?) */
      tex = nir_tex_instr_create(b->shader, 2);
      tex->op = nir_texop_txf;
      tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_u2u32(b, def(c, ci->getArgOperand(1))));
      tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_u2u32(b, def(c, ci->getArgOperand(2))));
   } else if (base.rfind("get_width", 0) == 0 || base.rfind("get_height", 0) == 0 ||
              base.rfind("get_depth", 0) == 0) {
      tex = nir_tex_instr_create(b->shader, 1);
      tex->op = nir_texop_txs;
      tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_u2u32(b, def(c, ci->getArgOperand(1))));
      tex->texture_index = texv.binding;
      tex->sampler_dim = dim;
      tex->dest_type = nir_type_uint32;
      tex->coord_components = 0;
      nir_def_init(&tex->instr, &tex->def, cc, 32);
      nir_builder_instr_insert(b, &tex->instr);
      unsigned comp = base[4] == 'w' ? 0 : (base[4] == 'h' ? 1 : 2);
      r.k = Val::DEF;
      r.d = nir_channel(b, &tex->def, comp);
      return r;
   } else {
      unsupported("texture op " + base);
   }
   tex->texture_index = texv.binding;
   tex->sampler_dim = dim;
   tex->coord_components = cc;
   Type *et = vt->getScalarType();
   tex->dest_type = et->isFloatingPointTy() ? nir_type_float32 : nir_type_uint32;
   nir_def_init(&tex->instr, &tex->def, 4, 32);
   nir_builder_instr_insert(b, &tex->instr);
   nir_def *res = fit_comps(b, &tex->def, ncomp(vt));
   if (bits(et) != 32)
      res = et->isFloatingPointTy() ? nir_f2fN(b, res, bits(et)) : nir_u2uN(b, res, bits(et));
   if (rt->isStructTy()) {
      Val a, s;
      a.k = Val::DEF;
      a.d = res;
      s.k = Val::DEF;
      s.d = nir_imm_intN_t(b, 0, bits(rt->getStructElementType(1)));
      r.k = Val::AGG;
      r.agg = {a, s};
   } else {
      r.k = Val::DEF;
      r.d = res;
   }
   return r;
}

static void
air_call(Ctx &c, const CallInst *ci)
{
   nir_builder *b = &c.b;
   Function *callee = ci->getCalledFunction();
   if (!callee)
      unsupported("indirect call");
   std::string name = callee->getName().str();
   Type *rt = ci->getType();

   if (callee->isIntrinsic()) {
      Intrinsic::ID id = callee->getIntrinsicID();
      auto a = [&](int i) { return def(c, ci->getArgOperand(i)); };
      switch (id) {
      case Intrinsic::lifetime_start:
      case Intrinsic::lifetime_end:
      case Intrinsic::dbg_value:
      case Intrinsic::dbg_declare:
      case Intrinsic::assume:
         return;
      case Intrinsic::fabs: set(c, ci, nir_fabs(b, a(0))); return;
      case Intrinsic::fma:
      case Intrinsic::fmuladd: set(c, ci, fma(b, a(0), a(1), a(2))); return;
      case Intrinsic::minnum: set(c, ci, nir_fmin(b, a(0), a(1))); return;
      case Intrinsic::maxnum: set(c, ci, nir_fmax(b, a(0), a(1))); return;
      case Intrinsic::floor: set(c, ci, nir_ffloor(b, a(0))); return;
      case Intrinsic::sqrt: set(c, ci, nir_fsqrt(b, a(0))); return;
      default: unsupported("llvm intrinsic " + name);
      }
   }
   if (name == "air2ir3.outpred") {
      return; /* collected by prepare_module */
   }
   if (name.rfind("air.", 0) != 0)
      unsupported("call to non-AIR function " + name + " (needs inlining / library linking)");

   std::vector<std::string> tk = split(name, '.');
   /* base op = tokens up to the first type / signedness token */
   std::string base;
   size_t ti = 1;
   for (; ti < tk.size(); ti++) {
      if (is_type_tok(tk[ti]) || tk[ti] == "s" || tk[ti] == "u" || tk[ti] == "f")
         break;
      base += (base.empty() ? "" : ".") + tk[ti];
   }
   bool sgn = ti < tk.size() && tk[ti] == "s";
   if (base.rfind("fast_", 0) == 0)
      base = base.substr(5);
   auto a = [&](int i) { return def(c, ci->getArgOperand(i)); };

   if (base.rfind("get_null_texture", 0) == 0) {
      Val v;
      v.k = Val::TEX;
      v.binding = -1; /* null texture: reads return 0 */
      c.vals[ci] = v;
      return;
   }
   if (base.find("texture") != std::string::npos) {
      c.vals[ci] = tex_call(c, ci, base);
      return;
   }
   if (base == "load.implicit_imageblock" && c.tile_fallback) {
      /* (i32 member offset, ushort2 coord, i32 ?, i16 ?) -> txf of the render target */
      nir_builder *b = &c.b;
      auto *offc = dyn_cast<ConstantInt>(ci->getArgOperand(0));
      if (!offc || !c.imageblock_rt.count(offc->getSExtValue()))
         unsupported("imageblock member");
      int texi = 30 - c.imageblock_rt[offc->getSExtValue()];
      c.fb_fetch_tex = std::max(c.fb_fetch_tex, texi);
      BITSET_SET(b->shader->info.textures_used, texi);
      b->shader->info.num_textures = std::max<unsigned>(b->shader->info.num_textures, texi + 1);
      nir_tex_instr *tex = nir_tex_instr_create(b->shader, 2);
      tex->op = nir_texop_txf;
      tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
      tex->dest_type = nir_type_float32;
      tex->coord_components = 2;
      tex->texture_index = texi;
      tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_u2u32(b, a(1)));
      tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(b, 0));
      nir_def_init(&tex->instr, &tex->def, 4, 32);
      nir_builder_instr_insert(b, &tex->instr);
      nir_def *res = fit_comps(b, &tex->def, ncomp(rt));
      if (bits(rt->getScalarType()) != 32)
         res = nir_f2fN(b, res, bits(rt->getScalarType()));
      set(c, ci, res);
      return;
   }
   if (base == "convert") {
      set(c, ci, convert(c, tk, a(0), rt, half_bits_observed(ci)));
      return;
   }
   if (base == "is_function_constant_defined") {
      auto *gv = dyn_cast<GlobalVariable>(ci->getArgOperand(0)->stripPointerCasts());
      int id = -1;
      if (gv) {
         auto pos = gv->getName().find("MTL_FC_INIT_");
         if (pos != StringRef::npos)
            id = atoi(gv->getName().data() + pos + 12);
      }
      set(c, ci, nir_imm_bool(b, c.fc_defined.count(id)));
      return;
   }
   if (base == "normalize_function_constant_predicate") {
      set(c, ci, to_bits(b, a(0), rt));
      return;
   }
   if (base == "discard_fragment") {
      nir_demote(b);
      b->shader->info.fs.uses_discard = true;
      return;
   }
   if (base == "wg.barrier") {
      _nir_barrier_indices ix = {};
      ix.execution_scope = SCOPE_WORKGROUP;
      ix.memory_scope = SCOPE_WORKGROUP;
      ix.memory_semantics = NIR_MEMORY_ACQ_REL;
      ix.memory_modes = (nir_variable_mode)(nir_var_mem_shared | nir_var_mem_ssbo);
      _nir_build_barrier(b, ix);
      return;
   }

   nir_def *r = nullptr;
   if (base == "fmax" || (base == "max" && rt->isFPOrFPVectorTy())) r = nir_fmax(b, a(0), a(1));
   else if (base == "fmin" || (base == "min" && rt->isFPOrFPVectorTy())) r = nir_fmin(b, a(0), a(1));
   else if (base == "max") r = sgn ? nir_imax(b, a(0), a(1)) : nir_umax(b, a(0), a(1));
   else if (base == "min") r = sgn ? nir_imin(b, a(0), a(1)) : nir_umin(b, a(0), a(1));
   else if (base == "fabs") r = nir_fabs(b, a(0));
   else if (base == "abs") r = nir_iabs(b, a(0));
   else if (base == "floor") r = nir_ffloor(b, a(0));
   else if (base == "ceil") r = nir_fceil(b, a(0));
   else if (base == "trunc") r = nir_ftrunc(b, a(0));
   else if (base == "rint") r = nir_fround_even(b, a(0));
   else if (base == "round") r = nir_ffloor(b, nir_fadd_imm(b, a(0), 0.5)); /* approx: Metal rounds half away from 0 */
   else if (base == "fract") r = nir_ffract(b, a(0));
   else if (base == "sqrt") r = nir_fsqrt(b, a(0));
   else if (base == "rsqrt") r = nir_frsq(b, a(0));
   else if (base == "sin") r = nir_fsin(b, a(0));
   else if (base == "cos") r = nir_fcos(b, a(0));
   else if (base == "tan") r = nir_ftan(b, a(0));
   else if (base == "asin") r = nir_asin(b, a(0));
   else if (base == "acos") r = nir_acos(b, a(0));
   else if (base == "atan") r = nir_atan(b, a(0));
   else if (base == "atan2") r = nir_atan2(b, a(0), a(1));
   else if (base == "exp2") r = nir_fexp2(b, a(0));
   else if (base == "log2") r = nir_flog2(b, a(0));
   else if (base == "exp") r = nir_fexp(b, a(0));
   else if (base == "log") r = nir_flog(b, a(0));
   else if (base == "pow" || base == "powr") r = nir_fpow(b, a(0), a(1));
   else if (base == "saturate") r = nir_fsat(b, a(0));
   else if (base == "clamp" && rt->isFPOrFPVectorTy()) r = nir_fmin(b, nir_fmax(b, a(0), a(1)), a(2));
   else if (base == "clamp") r = sgn ? nir_imin(b, nir_imax(b, a(0), a(1)), a(2)) : nir_umin(b, nir_umax(b, a(0), a(1)), a(2));
   else if (base == "mix") r = nir_flrp(b, a(0), a(1), a(2));
   else if (base == "fma") r = fma(b, a(0), a(1), a(2));
   else if (base == "dot") r = nir_fdot(b, a(0), a(1));
   else if (base == "sign") r = nir_fsign(b, a(0));
   else if (base == "step") r = nir_b2fN(b, nir_fge(b, a(1), a(0)), bits(rt));
   else if (base == "smoothstep") r = nir_smoothstep(b, a(0), a(1), a(2));
   else if (base == "length") r = nir_fast_length(b, a(0));
   else if (base == "normalize") r = nir_fast_normalize(b, a(0));
   else if (base == "distance") r = nir_fast_distance(b, a(0), a(1));
   else if (base == "cross") r = nir_cross3(b, a(0), a(1));
   else if (base == "dfdx") r = nir_ddx(b, a(0));
   else if (base == "dfdy") r = nir_ddy(b, a(0));
   else if (base == "fwidth") r = nir_fadd(b, nir_fabs(b, nir_ddx(b, a(0))), nir_fabs(b, nir_ddy(b, a(0))));
   else if (base == "any") r = a(0)->num_components > 1 ? nir_bany(b, a(0)) : a(0);
   else if (base == "all") r = a(0)->num_components > 1 ? nir_ball(b, a(0)) : a(0);
   else if (base == "unpack.unorm4x8") r = nir_unpack_unorm_4x8(b, a(0));
   else if (base == "pack.unorm4x8") r = nir_pack_unorm_4x8(b, a(0));
   else if (base == "select") r = nir_bcsel(b, a(2), a(1), a(0));
   else if (base == "simd_sum") {
      _nir_reduce_indices ix = {};
      ix.reduction_op = rt->isFPOrFPVectorTy() ? nir_op_fadd : nir_op_iadd;
      r = _nir_build_reduce(b, a(0), ix);
   } else if (base == "quad_shuffle_xor") {
      auto *m = dyn_cast<ConstantInt>(ci->getArgOperand(1));
      if (!m)
         unsupported("dynamic quad_shuffle_xor");
      switch (m->getZExtValue() & 3) {
      case 0: r = a(0); break;
      case 1: r = nir_quad_swap_horizontal(b, a(0)); break;
      case 2: r = nir_quad_swap_vertical(b, a(0)); break;
      default: r = nir_quad_swap_diagonal(b, a(0)); break;
      }
   }
   else
      unsupported("AIR intrinsic " + name);
   set(c, ci, to_bits(b, r, rt));
}

/* ------------------------------------------------------------ instrs */

static nir_def *
fma(nir_builder *b, nir_def *x, nir_def *y, nir_def *z)
{
   /* the A5xx has no fused multiply-add for ir3 (lower_ffma32) */
   nir_float_muladd_support m = x->bit_size == 16 ? b->shader->options->float_mul_add16
                                                   : b->shader->options->float_mul_add32;
   if (!(m & nir_float_muladd_support_has_ffma))
      return nir_fadd(b, nir_fmul(b, x, y), z);
   return nir_ffma(b, x, y, z);
}

static nir_def *
cmp(Ctx &c, const CmpInst *ci)
{
   nir_builder *b = &c.b;
   nir_def *x = def(c, ci->getOperand(0)), *y = def(c, ci->getOperand(1));
   switch (ci->getPredicate()) {
   case CmpInst::FCMP_OEQ: case CmpInst::FCMP_UEQ: return nir_feq(b, x, y);
   case CmpInst::FCMP_ONE: case CmpInst::FCMP_UNE: return nir_fneu(b, x, y);
   case CmpInst::FCMP_OLT: case CmpInst::FCMP_ULT: return nir_flt(b, x, y);
   case CmpInst::FCMP_OGE: case CmpInst::FCMP_UGE: return nir_fge(b, x, y);
   case CmpInst::FCMP_OGT: case CmpInst::FCMP_UGT: return nir_flt(b, y, x);
   case CmpInst::FCMP_OLE: case CmpInst::FCMP_ULE: return nir_fge(b, y, x);
   case CmpInst::FCMP_ORD: return nir_iand(b, nir_feq(b, x, x), nir_feq(b, y, y));
   case CmpInst::FCMP_UNO: return nir_ior(b, nir_fneu(b, x, x), nir_fneu(b, y, y));
   case CmpInst::FCMP_TRUE: return nir_imm_true(b);
   case CmpInst::FCMP_FALSE: return nir_imm_false(b);
   case CmpInst::ICMP_EQ: return nir_ieq(b, x, y);
   case CmpInst::ICMP_NE: return nir_ine(b, x, y);
   case CmpInst::ICMP_ULT: return nir_ult(b, x, y);
   case CmpInst::ICMP_UGE: return nir_uge(b, x, y);
   case CmpInst::ICMP_UGT: return nir_ult(b, y, x);
   case CmpInst::ICMP_ULE: return nir_uge(b, y, x);
   case CmpInst::ICMP_SLT: return nir_ilt(b, x, y);
   case CmpInst::ICMP_SGE: return nir_ige(b, x, y);
   case CmpInst::ICMP_SGT: return nir_ilt(b, y, x);
   case CmpInst::ICMP_SLE: return nir_ige(b, y, x);
   default: unsupported("compare predicate");
   }
}

static nir_def *
binop(Ctx &c, const BinaryOperator *bo)
{
   nir_builder *b = &c.b;
   nir_def *x = def(c, bo->getOperand(0)), *y = def(c, bo->getOperand(1));
   switch (bo->getOpcode()) {
   case Instruction::FAdd: return nir_fadd(b, x, y);
   case Instruction::FSub: return nir_fsub(b, x, y);
   case Instruction::FMul: return nir_fmul(b, x, y);
   case Instruction::FDiv: return nir_fdiv(b, x, y);
   case Instruction::FRem: return nir_fmod(b, x, y); /* sign differs from C fmod; fine for PoC */
   case Instruction::Add: return nir_iadd(b, x, y);
   case Instruction::Sub: return nir_isub(b, x, y);
   case Instruction::Mul: return nir_imul(b, x, y);
   case Instruction::UDiv: return nir_udiv(b, x, y);
   case Instruction::SDiv: return nir_idiv(b, x, y);
   case Instruction::URem: return nir_umod(b, x, y);
   case Instruction::SRem: return nir_irem(b, x, y);
   case Instruction::Shl: return nir_ishl(b, x, nir_u2u32(b, y));
   case Instruction::LShr: return nir_ushr(b, x, nir_u2u32(b, y));
   case Instruction::AShr: return nir_ishr(b, x, nir_u2u32(b, y));
   case Instruction::And: return nir_iand(b, x, y);
   case Instruction::Or: return nir_ior(b, x, y);
   case Instruction::Xor: return nir_ixor(b, x, y);
   default: unsupported(std::string("binary op ") + bo->getOpcodeName());
   }
}

static nir_def *
castop(Ctx &c, const CastInst *ci)
{
   nir_builder *b = &c.b;
   nir_def *x = def(c, ci->getOperand(0));
   Type *dt = ci->getDestTy();
   unsigned db = bits(dt);
   bool rtne = db == 16 && dt->isFPOrFPVectorTy() && half_bits_observed(ci);
   switch (ci->getOpcode()) {
   case Instruction::FPTrunc:
   case Instruction::FPExt: return rtne ? to_f16_rtne(b, x, 'f') : nir_f2fN(b, x, db);
   case Instruction::SIToFP:
      return x->bit_size == 1 ? nir_b2fN(b, x, db) : rtne ? to_f16_rtne(b, x, 's') : nir_i2fN(b, x, db);
   case Instruction::UIToFP:
      return x->bit_size == 1 ? nir_b2fN(b, x, db) : rtne ? to_f16_rtne(b, x, 'u') : nir_u2fN(b, x, db);
   case Instruction::FPToSI: return nir_f2iN(b, x, db);
   case Instruction::FPToUI: return nir_f2uN(b, x, db);
   case Instruction::ZExt: return x->bit_size == 1 ? nir_b2iN(b, x, db) : nir_u2uN(b, x, db);
   case Instruction::SExt: return x->bit_size == 1 ? nir_ineg(b, nir_b2iN(b, x, db)) : nir_i2iN(b, x, db);
   case Instruction::Trunc: return db == 1 ? nir_ine_imm(b, nir_iand_imm(b, x, 1), 0) : nir_u2uN(b, x, db);
   case Instruction::BitCast: {
      unsigned dn = ncomp(dt);
      if (x->bit_size * x->num_components != db * dn)
         unsupported("bitcast size");
      return x->bit_size == db ? x : nir_bitcast_vector(b, x, db);
   }
   default: unsupported(std::string("cast ") + ci->getOpcodeName());
   }
}

static Val
undef_like(Ctx &c, Type *t)
{
   Val v;
   if (t->isStructTy() || t->isArrayTy()) {
      v.k = Val::AGG;
      unsigned n = t->isStructTy() ? t->getStructNumElements() : t->getArrayNumElements();
      for (unsigned i = 0; i < n; i++)
         v.agg.push_back(undef_like(c, t->isStructTy() ? t->getStructElementType(i) : t->getArrayElementType()));
      return v;
   }
   v.k = Val::DEF;
   v.d = imm_const(c, UndefValue::get(t), t);
   return v;
}

static void
phi_stores(Ctx &c, const BasicBlock *from)
{
   for (const BasicBlock *succ : successors(from))
      for (const PHINode &phi : succ->phis()) {
         const Value *in = phi.getIncomingValueForBlock(from);
         nir_def *d = def(c, in);
         nir_store_var(&c.b, c.phis[&phi], d, (1u << d->num_components) - 1);
      }
}

static void
instr(Ctx &c, const Instruction &I)
{
   nir_builder *b = &c.b;
   if (auto *bo = dyn_cast<BinaryOperator>(&I)) {
      set(c, &I, binop(c, bo));
   } else if (auto *un = dyn_cast<UnaryOperator>(&I)) {
      if (un->getOpcode() != Instruction::FNeg)
         unsupported("unary op");
      set(c, &I, nir_fneg(b, def(c, un->getOperand(0))));
   } else if (auto *ci = dyn_cast<CmpInst>(&I)) {
      set(c, &I, cmp(c, ci));
   } else if (auto *si = dyn_cast<SelectInst>(&I)) {
      Val &t = get(c, si->getTrueValue());
      Val tv = t;
      Val fv = get(c, si->getFalseValue());
      if (tv.k == Val::DEF) {
         nir_def *cond = def(c, si->getCondition());
         set(c, &I, nir_bcsel(b, cond, tv.d, fv.d));
      } else if ((tv.k == Val::TEX && fv.k == Val::PTR && fv.space == 0) ||
                 (fv.k == Val::TEX && tv.k == Val::PTR && tv.space == 0)) {
         c.vals[&I] = tv.k == Val::TEX ? tv : fv;
      } else if ((tv.k == Val::TEX || tv.k == Val::SMP) && fv.k == tv.k &&
                 (tv.binding == fv.binding || fv.binding < 0 || tv.binding < 0)) {
         /* select between a texture and the null texture: keep the real one */
         c.vals[&I] = tv.binding >= 0 ? tv : fv;
      } else if (tv.k == Val::PTR && fv.k == Val::PTR && tv.space == fv.space && tv.binding == fv.binding) {
         Val r = tv;
         r.off = nir_bcsel(b, def(c, si->getCondition()), tv.off, fv.off);
         c.vals[&I] = r;
      } else {
         unsupported("select of non-values");
      }
   } else if (auto *cast = dyn_cast<CastInst>(&I)) {
      if (cast->getOpcode() == Instruction::AddrSpaceCast ||
          (cast->getOpcode() == Instruction::BitCast && cast->getType()->isPointerTy())) {
         c.vals[&I] = get(c, cast->getOperand(0));
         return;
      }
      set(c, &I, castop(c, cast));
   } else if (auto *ee = dyn_cast<ExtractElementInst>(&I)) {
      nir_def *v = def(c, ee->getVectorOperand());
      if (auto *k = dyn_cast<ConstantInt>(ee->getIndexOperand()))
         set(c, &I, nir_channel(b, v, k->getZExtValue()));
      else
         set(c, &I, nir_vector_extract(b, v, nir_u2u32(b, def(c, ee->getIndexOperand()))));
   } else if (auto *ie = dyn_cast<InsertElementInst>(&I)) {
      nir_def *v = def(c, ie->getOperand(0)), *e = def(c, ie->getOperand(1));
      auto *k = dyn_cast<ConstantInt>(ie->getOperand(2));
      if (!k)
         set(c, &I, nir_vector_insert(b, v, e, nir_u2u32(b, def(c, ie->getOperand(2)))));
      else
         set(c, &I, nir_vector_insert_imm(b, v, e, k->getZExtValue()));
   } else if (auto *sv = dyn_cast<ShuffleVectorInst>(&I)) {
      nir_def *x = def(c, sv->getOperand(0)), *y = def(c, sv->getOperand(1));
      unsigned nx = x->num_components;
      nir_scalar comps[NIR_MAX_VEC_COMPONENTS];
      ArrayRef<int> mask = sv->getShuffleMask();
      for (unsigned i = 0; i < mask.size(); i++) {
         int m = mask[i] < 0 ? 0 : mask[i];
         comps[i] = (unsigned)m < nx ? nir_get_scalar(x, m) : nir_get_scalar(y, m - nx);
      }
      set(c, &I, nir_vec_scalars(b, comps, mask.size()));
   } else if (auto *iv = dyn_cast<InsertValueInst>(&I)) {
      Val agg = get(c, iv->getAggregateOperand());
      if (agg.k != Val::AGG)
         agg = undef_like(c, iv->getType());
      if (iv->getNumIndices() != 1)
         unsupported("nested insertvalue");
      agg.agg[iv->getIndices()[0]] = get(c, iv->getInsertedValueOperand());
      c.vals[&I] = agg;
   } else if (auto *ev = dyn_cast<ExtractValueInst>(&I)) {
      Val agg = get(c, ev->getAggregateOperand());
      for (unsigned idx : ev->getIndices()) {
         if (agg.k != Val::AGG)
            unsupported("extractvalue of non-aggregate");
         Val nv = agg.agg[idx];
         agg = nv;
      }
      c.vals[&I] = agg;
   } else if (auto *g = dyn_cast<GetElementPtrInst>(&I)) {
      c.vals[&I] = gep(c, g);
   } else if (auto *ld = dyn_cast<LoadInst>(&I)) {
      Val p = get(c, ld->getPointerOperand());
      if (p.k != Val::PTR)
         unsupported("load from " + str(ld->getPointerOperand()));
      if (!ld->getType()->isSingleValueType() || ld->getType()->isPointerTy())
         unsupported("aggregate/pointer load");
      set(c, &I, mem_load(c, p, ld->getType(), ld->getAlign().value()));
   } else if (auto *st = dyn_cast<StoreInst>(&I)) {
      Val p = get(c, st->getPointerOperand());
      if (p.k != Val::PTR)
         unsupported("store to " + str(st->getPointerOperand()));
      mem_store(c, p, def(c, st->getValueOperand()), st->getAlign().value());
   } else if (auto *call = dyn_cast<CallInst>(&I)) {
      air_call(c, call);
   } else if (auto *phi = dyn_cast<PHINode>(&I)) {
      set(c, &I, nir_load_var(b, c.phis[phi]));
   } else if (isa<FreezeInst>(&I)) {
      c.vals[&I] = get(c, I.getOperand(0));
   } else if (auto *ret = dyn_cast<ReturnInst>(&I)) {
      store_outputs(c, ret->getReturnValue());
      if (!c.impl->structured)
         nir_goto(b, c.impl->end_block);
   } else if (auto *br = dyn_cast<BranchInst>(&I)) {
      phi_stores(c, I.getParent());
      if (br->isUnconditional())
         nir_goto(b, c.blocks[br->getSuccessor(0)]);
      else
         nir_goto_if(b, c.blocks[br->getSuccessor(0)], def(c, br->getCondition()), c.blocks[br->getSuccessor(1)]);
   } else if (auto *sw = dyn_cast<SwitchInst>(&I)) {
      phi_stores(c, I.getParent());
      nir_def *v = def(c, sw->getCondition());
      for (auto &cs : sw->cases()) {
         nir_block *next = nir_block_create(c.impl);
         exec_list_push_tail(&c.impl->body, &next->cf_node.node);
         exec_list_push_tail(&c.impl->cf_tree_order, &next->cf_tree_order);
         next->cf_node.parent = &c.impl->cf_node;
         nir_def *cond = nir_ieq_imm(b, v, cs.getCaseValue()->getZExtValue());
         nir_goto_if(b, c.blocks[cs.getCaseSuccessor()], cond, next);
         b->cursor = nir_after_block(next);
      }
      nir_goto(b, c.blocks[sw->getDefaultDest()]);
   } else if (isa<UnreachableInst>(&I)) {
      nir_goto(b, c.impl->end_block);
   } else {
      unsupported(std::string("instruction ") + I.getOpcodeName());
   }
}

/* ------------------------------------------------------------ driver */

/* the LLVM constant of type T for a function-constant value (bit pattern, see fc_lane_bits) */
static Constant *
fc_constant(Type *t, uint32_t val)
{
   Type *et = t->getScalarType();
   if (!et->isIntegerTy() && !et->isHalfTy() && !et->isFloatTy() && !et->isDoubleTy())
      unsupported("function constant of a non-scalar, non-vector type");
   std::vector<Constant *> lanes;
   for (unsigned i = 0; i < ncomp(t); i++) {
      APInt v(bits(t), fc_lane_bits(t, val, i));
      lanes.push_back(et->isIntegerTy() ? (Constant *)ConstantInt::get(et, v)
                                        : ConstantFP::get(et, APFloat(et->getFltSemantics(), v)));
   }
   return isa<FixedVectorType>(t) ? ConstantVector::get(lanes) : lanes[0];
}

/* LLVM-level preparation of the AIR module:
 *  - bake function constants (MTL_FC_INIT_<id> globals, is_function_constant_defined)
 *  - run the static initialisers (they compute derived predicates) at entry
 *  - mark predicated outputs with a marker call so their predicate folds
 *  - inline all helper functions and clean up with standard LLVM passes */
static void
prepare_module(Ctx &c, Module &M)
{
   const char *stages[] = { "air.vertex", "air.fragment", "air.kernel" };
   const MDNode *entry = nullptr;
   for (int i = 0; i < 3 && !entry; i++)
      if (NamedMDNode *nm = M.getNamedMetadata(stages[i]))
         if (nm->getNumOperands())
            entry = nm->getOperand(0);
   if (!entry)
      unsupported("no !air.vertex/!air.fragment/!air.kernel entry point");
   Function *F = cast<Function>(cast<ValueAsMetadata>(entry->getOperand(0))->getValue());
   LLVMContext &ctx = M.getContext();

   for (GlobalVariable &gv : M.globals()) {
      size_t pos = gv.getName().find("MTL_FC_INIT_");
      if (pos == StringRef::npos)
         continue;
      int id = atoi(gv.getName().data() + pos + 12);
      std::string ids = std::to_string(id);
      uint32_t val = c.fc_vals.count(ids) ? c.fc_vals[ids] : 0;
      for (User *u : make_early_inc_range(gv.users())) {
         if (auto *ld = dyn_cast<LoadInst>(u)) {
            Constant *k = fc_constant(ld->getType(), val);
            ld->replaceAllUsesWith(k);
            ld->eraseFromParent();
         } else if (auto *call = dyn_cast<CallInst>(u)) {
            if (call->getCalledFunction() &&
                call->getCalledFunction()->getName() == "air.is_function_constant_defined") {
               call->replaceAllUsesWith(ConstantInt::getBool(ctx, c.fc_defined.count(id)));
               call->eraseFromParent();
            }
         }
      }
   }

   /* air.normalize_function_constant_predicate(i8 x) -> (x != 0) */
   for (Function &f : M)
      if (f.getName().starts_with("air.normalize_function_constant_predicate"))
         for (User *u : make_early_inc_range(f.users()))
            if (auto *call = dyn_cast<CallInst>(u)) {
               IRBuilder<> nb(call);
               Value *x = call->getArgOperand(0);
               Value *r = nb.CreateZExt(nb.CreateICmpNE(x, Constant::getNullValue(x->getType())), call->getType());
               call->replaceAllUsesWith(r);
               call->eraseFromParent();
            }

   IRBuilder<> irb(&*F->getEntryBlock().getFirstInsertionPt());
   if (GlobalVariable *ctors = M.getGlobalVariable("llvm.global_ctors"))
      if (auto *arr = dyn_cast<ConstantArray>(ctors->getInitializer()))
         for (const Use &op : arr->operands())
            if (auto *cs = dyn_cast<ConstantStruct>(op.get()))
               if (auto *cf = dyn_cast<Function>(cs->getOperand(1)))
                  irb.CreateCall(cf);

   if (entry->getNumOperands() > 2 && !M.getNamedMetadata("air.kernel")) {
      const MDNode *outs = cast<MDNode>(entry->getOperand(1));
      FunctionCallee marker = M.getOrInsertFunction(
         "air2ir3.outpred", FunctionType::get(Type::getVoidTy(ctx), { Type::getInt32Ty(ctx), Type::getInt8Ty(ctx) }, false));
      for (unsigned i = 0; i < outs->getNumOperands(); i++) {
         auto *n = cast<MDNode>(outs->getOperand(i));
         auto *k = dyn_cast<MDString>(n->getOperand(0));
         if (!k || k->getString() != "air.function_constant")
            continue;
         auto *pn = cast<MDNode>(n->getOperand(1));
         auto *pg = cast<GlobalVariable>(cast<ValueAsMetadata>(pn->getOperand(0))->getValue());
         for (BasicBlock &bb : *F)
            if (auto *ret = dyn_cast<ReturnInst>(bb.getTerminator())) {
               IRBuilder<> rb(ret);
               Value *pv = rb.CreateLoad(Type::getInt8Ty(ctx), pg);
               rb.CreateCall(marker, { rb.getInt32(i), pv });
            }
      }
   }

   for (Function &f : M)
      if (&f != F && !f.isDeclaration()) {
         f.removeFnAttr(Attribute::NoInline);
         f.addFnAttr(Attribute::AlwaysInline);
      }

   LoopAnalysisManager LAM;
   FunctionAnalysisManager FAM;
   CGSCCAnalysisManager CGAM;
   ModuleAnalysisManager MAM;
   PassBuilder PB;
   PB.registerModuleAnalyses(MAM);
   PB.registerCGSCCAnalyses(CGAM);
   PB.registerFunctionAnalyses(FAM);
   PB.registerLoopAnalyses(LAM);
   PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);
   ModulePassManager MPM;
   if (auto e = PB.parsePassPipeline(MPM, "always-inline,function(sroa,early-cse,gvn,sccp,simplifycfg,adce)"))
      unsupported("pass pipeline: " + toString(std::move(e)));
   MPM.run(M, MAM);

   /* Static-initialiser-computed globals (fc predicates, derived flags):
    * once specialised, every store writes the same constant, so loads can
    * take it (the initialiser runs before any shader code). Iterate. */
   for (int iter = 0; iter < 4; iter++) {
      bool progress = false;
      for (GlobalVariable &gv : M.globals()) {
         if (gv.isConstant() || !gv.hasLocalLinkage() || gv.getAddressSpace() != 2)
            continue;
         /* byte offset -> stored constant (nullptr = conflicting / unknown) */
         std::map<int64_t, Constant *> stores;
         std::vector<std::pair<int64_t, LoadInst *>> loads;
         std::vector<StoreInst *> all_stores;
         bool ok = true;
         std::vector<std::pair<Value *, int64_t>> work = { { &gv, 0 } };
         while (!work.empty() && ok) {
            auto [ptr, off] = work.back();
            work.pop_back();
            for (User *u : ptr->users()) {
               if (auto *gep = dyn_cast<GEPOperator>(u)) {
                  APInt o(64, 0);
                  if (gep->getPointerOperand() != ptr || !gep->accumulateConstantOffset(*c.dl, o)) {
                     ok = false;
                     break;
                  }
                  work.push_back({ gep, off + o.getSExtValue() });
               } else if (auto *st = dyn_cast<StoreInst>(u)) {
                  auto *k = dyn_cast<Constant>(st->getValueOperand());
                  all_stores.push_back(st);
                  if (st->getPointerOperand() != ptr)
                     ok = false;
                  else if (!stores.count(off))
                     stores[off] = k;
                  else if (stores[off] != k)
                     stores[off] = nullptr;
               } else if (auto *ld = dyn_cast<LoadInst>(u)) {
                  loads.push_back({ off, ld });
               } else if (auto *ce = dyn_cast<ConstantExpr>(u)) {
                  if (ce->getOpcode() == Instruction::AddrSpaceCast || ce->getOpcode() == Instruction::BitCast)
                     continue; /* llvm.compiler.used etc. */
                  ok = false;
               } else if (!isa<Constant>(u)) {
                  ok = false;
               }
            }
         }
         if (!ok)
            continue;
         if (loads.empty()) {
            /* write-only after specialisation: drop the stores */
            for (StoreInst *st : all_stores)
               st->eraseFromParent();
            progress |= !all_stores.empty();
            continue;
         }
         for (auto &[off, ld] : loads) {
            auto it = stores.find(off);
            if (it == stores.end() || !it->second || it->second->getType() != ld->getType())
               continue;
            ld->replaceAllUsesWith(it->second);
            ld->eraseFromParent();
            progress = true;
         }
      }
      if (!progress)
         break;
      ModulePassManager MPM2;
      (void)PB.parsePassPipeline(MPM2, "function(early-cse,sccp,simplifycfg,adce)");
      MPM2.run(M, MAM);
   }
   if (c.dump_ll)
      M.print(outs(), nullptr);

   for (BasicBlock &bb : *F)
      for (Instruction &I : bb)
         if (auto *call = dyn_cast<CallInst>(&I))
            if (call->getCalledFunction() && call->getCalledFunction()->getName() == "air2ir3.outpred") {
               auto *k = dyn_cast<ConstantInt>(call->getArgOperand(1));
               if (!k)
                  unsupported("function-constant output predicate did not fold");
               c.out_pred[cast<ConstantInt>(call->getArgOperand(0))->getZExtValue()] = !k->isZero();
            }
}

static nir_shader *
build_nir(Ctx &c, const nir_shader_compiler_options *opts)
{
   Module &M = *c.mod;
   /* find the entry point and its stage */
   const char *stages[] = { "air.vertex", "air.fragment", "air.kernel" };
   mesa_shader_stage st[] = { MESA_SHADER_VERTEX, MESA_SHADER_FRAGMENT, MESA_SHADER_COMPUTE };
   const MDNode *entry = nullptr;
   for (int i = 0; i < 3 && !entry; i++)
      if (NamedMDNode *nm = M.getNamedMetadata(stages[i]))
         if (nm->getNumOperands()) {
            entry = nm->getOperand(0);
            c.stage = st[i];
         }
   if (!entry)
      unsupported("no !air.vertex/!air.fragment/!air.kernel entry point");
   c.fn = cast<Function>(cast<ValueAsMetadata>(entry->getOperand(0))->getValue());

   /* constexpr samplers: !air.sampler_states = !{!{!"air.sampler_state", ptr @g}}.
    * Each takes the lowest sampler slot that no [[sampler(n)]] argument uses. The A5xx has 16
    * sampler slots: s#16 + k (the old assignment, reached through sam.s2en) read slot k on
    * hardware, i.e. the API sampler bound there or fd5's all-zero dummy (nearest, repeat): the
    * shader sweep's 37 constexpr-sampler failures and mtl-probe M11 apl_fast on boot 92
    * (docs/metal-shader-sweep.md §11).
    * An argument that only exists under a function constant is described as
    * !{i32 n, !"air.function_constant", !fc, !"air.sampler", !"air.location_index", i32 k, ...}
    * (CoreAnimation's img_samp_0/1 in fixed_frag_lph_c{ph,pf}): parsed as setup_args does, so its
    * slot is reserved too. Looking for "air.sampler" at operand 1 only missed those: the three
    * constexpr samplers of fixed_frag took slots 0..2, the emitter put them over the samplers CA
    * bound there, and every image layer sampled through CA's nearest "unused_sampler" (the
    * blocky blurs, boot 150). The slot is reserved whether or not the constant enables the
    * argument (the digest of a specialised set does not change the slot layout). */
   bool smp_used[16] = {};
   if (auto *args = dyn_cast<MDNode>(entry->getOperand(2)))
      for (const MDOperand &op : args->operands()) {
         auto *an = dyn_cast<MDNode>(op.get());
         if (!an || an->getNumOperands() < 2 || !mdconst::dyn_extract_or_null<ConstantInt>(an->getOperand(0)))
            continue;
         ArgInfo a = parse_arg_md(an, true);
         if (a.kind == "air.function_constant" && !a.strs.empty())
            a.kind = a.strs.at(0);
         if (a.kind != "air.sampler" || !a.ints.count("air.location_index"))
            continue;
         long li = a.ints["air.location_index"];
         if (li >= 0 && li < 16)
            smp_used[li] = true;
      }
   if (NamedMDNode *ss = M.getNamedMetadata("air.sampler_states"))
      for (unsigned i = 0; i < ss->getNumOperands(); i++) {
         MDNode *n = ss->getOperand(i);
         auto *gv = cast<GlobalVariable>(cast<ValueAsMetadata>(n->getOperand(1))->getValue());
         int idx = 0;
         while (idx < 16 && smp_used[idx])
            idx++;
         if (idx == 16)
            unsupported("constexpr sampler: no free sampler slot (the A5xx has 16)");
         smp_used[idx] = true;
         c.const_samplers[gv] = idx;
         uint64_t bitsv = 0;
         if (auto *ci = dyn_cast<ConstantInt>(gv->getInitializer()))
            bitsv = ci->getZExtValue();
         char buf[128];
         snprintf(buf, sizeof buf, "{\"constexpr_sampler\":%d,\"packed_state\":\"0x%016llx\"}", idx,
                  (unsigned long long)bitsv);
         jadd(c, buf);
      }

   c.b = nir_builder_init_simple_shader(c.stage, opts, "%s", c.fn->getName().str().c_str());
   nir_builder *b = &c.b;
   c.impl = nir_shader_get_entrypoint(b->shader);
   if (c.stage == MESA_SHADER_COMPUTE)
      b->shader->info.workgroup_size_variable = true;

   if (c.stage != MESA_SHADER_COMPUTE)
      setup_outputs(c, cast<MDNode>(entry->getOperand(1)));
   setup_args(c, cast<MDNode>(entry->getOperand(2)));

   bool multi = c.fn->size() > 1;
   if (multi) {
      c.impl->structured = false;
      for (const BasicBlock &bb : *c.fn) {
         for (const PHINode &phi : bb.phis()) {
            if (!phi.getType()->isSingleValueType() || phi.getType()->isPointerTy())
               unsupported("phi of aggregate/pointer");
            c.phis[&phi] = nir_local_variable_create(c.impl, glsl_of(phi.getType()), "phi");
         }
      }
      /* entry block: the arguments were loaded into the start block, which
       * then jumps to the NIR block of the first LLVM block */
      for (const BasicBlock &bb : *c.fn) {
         nir_block *nb = nir_block_create(c.impl);
         exec_list_push_tail(&c.impl->body, &nb->cf_node.node);
         exec_list_push_tail(&c.impl->cf_tree_order, &nb->cf_tree_order);
         nb->cf_node.parent = &c.impl->cf_node;
         c.blocks[&bb] = nb;
      }
      nir_goto(b, c.blocks[&c.fn->getEntryBlock()]);
   }
   /* reverse post order: every definition is translated before its uses
    * (phis are carried through variables) */
   ReversePostOrderTraversal<Function *> rpot(c.fn);
   for (BasicBlock *bb : rpot) {
      if (multi)
         b->cursor = nir_after_block(c.blocks[bb]);
      for (const Instruction &I : *bb)
         instr(c, I);
   }
   b->shader->info.num_ubos = c.max_ubo;
   b->shader->info.num_ssbos = c.max_ssbo;
   b->shader->info.shared_size = c.shared_size;
   if (multi) {
      nir_sort_unstructured_blocks(c.impl);
      nir_validate_shader(b->shader, "after air2nir (unstructured)");
      NIR_PASS(_, b->shader, nir_lower_goto_ifs);
      nir_progress(true, nir_shader_get_entrypoint(b->shader), nir_metadata_none);
      NIR_PASS(_, b->shader, nir_repair_ssa);
   }
   NIR_PASS(_, b->shader, nir_lower_vars_to_ssa);
   if (c.stage == MESA_SHADER_COMPUTE)
      NIR_PASS(_, b->shader, nir_lower_compute_system_values, NULL);
   nir_validate_shader(b->shader, "after air2nir");
   return b->shader;
}

/* nir_lower_bit_size callback: a 16-bit fexp2 runs at 32 bits (no working hexp2 on the A506) */
static unsigned
a5xx_lower_bit_size(const nir_instr *instr, UNUSED void *data)
{
   if (instr->type != nir_instr_type_alu)
      return 0;
   const nir_alu_instr *alu = nir_instr_as_alu(instr);
   return alu->op == nir_op_fexp2 && alu->def.bit_size == 16 ? 32 : 0;
}

/* Let ir3 push constant-buffer reads that sit behind branches.
 *
 * ir3 turns a load_ubo with a constant offset into a const-file read (the
 * driver uploads the range before the draw) only when the load is in the
 * top-level block or marked CAN_SPECULATE (ir3_nir_is_prefetchable). Without
 * the flag every Metal `constant` read inside an if stayed an ldc, a memory
 * load with an (sy) wait. A Metal constant buffer is read-only for the whole
 * draw, so reading it early returns the same bytes and the results do not
 * change; the flag also lets NIR flatten such ifs into selects.
 *
 * The catch is binding: a pushed range is uploaded for every draw, and the
 * emitter refuses a draw whose pushed buffer is not bound, while an ldc behind
 * an untaken branch never touches it. So by default only buffers the shader
 * reads unconditionally anyway (a top-level load after ir3_finalize_nir's
 * optimisation, i.e. with the function constants folded) get the flag: the
 * draw needs them bound already. -ubo-speculate-all flags every constant
 * buffer (for an emitter that uploads zeros for an unbound pushed buffer);
 * -no-ubo-speculate restores the old code. docs/metal-shader-perf.md §3.1. */
static unsigned
mark_ubo_speculatable(nir_shader *nir, int mode)
{
   if (!mode)
      return 0;
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   uint32_t always = 0; /* UBO blocks with a load in the top-level block */
   nir_foreach_block (block, impl) {
      nir_foreach_instr (instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
         if (in->intrinsic == nir_intrinsic_load_ubo && nir_src_is_const(in->src[0]) &&
             block->cf_node.parent->type == nir_cf_node_function && nir_src_as_uint(in->src[0]) < 32)
            always |= 1u << nir_src_as_uint(in->src[0]);
      }
   }
   unsigned n = 0;
   nir_foreach_block (block, impl) {
      nir_foreach_instr (instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
         if (in->intrinsic != nir_intrinsic_load_ubo || !nir_src_is_const(in->src[0]) ||
             block->cf_node.parent->type == nir_cf_node_function)
            continue;
         unsigned blk = nir_src_as_uint(in->src[0]);
         if (mode < 2 && (blk >= 32 || !(always & (1u << blk))))
            continue;
         nir_intrinsic_set_access(in, (gl_access_qualifier)(nir_intrinsic_access(in) | ACCESS_NON_WRITEABLE |
                                                            ACCESS_CAN_REORDER | ACCESS_CAN_SPECULATE));
         n++;
      }
   }
   return n;
}

int
main(int argc, char **argv)
{
   std::string in, out_bin, out_json;
   bool dump_nir = false, dump_ll = false;
   Ctx c;
   for (int i = 1; i < argc; i++) {
      std::string a = argv[i];
      if (a == "-o" && i + 1 < argc)
         out_bin = argv[++i];
      else if (a == "-r" && i + 1 < argc)
         out_json = argv[++i];
      else if (a == "-nir")
         dump_nir = true;
      else if (a == "-ll")
         dump_ll = true;
      else if (a == "-tile-fallback")
         c.tile_fallback = true;
      else if (a == "-no-ubo-speculate")
         c.ubo_speculate = 0;
      else if (a == "-ubo-speculate-all")
         c.ubo_speculate = 2;
      else if (a == "-fc" && i + 1 < argc) {
         std::string kv = argv[++i];
         auto eq = kv.find('=');
         if (eq == std::string::npos) {
            fprintf(stderr, "air2ir3: -fc needs ID=VALUE\n");
            return 2;
         }
         /* the value's bit pattern: decimal, 0x hex, or negative */
         c.fc_vals[std::to_string(atoi(kv.c_str()))] = (uint32_t)strtoll(kv.c_str() + eq + 1, nullptr, 0);
         c.fc_defined.insert(atoi(kv.c_str()));
      } else if (a == "-fcdef" && i + 1 < argc)
         c.fc_defined.insert(atoi(argv[++i]));
      else
         in = a;
   }
   if (in.empty()) {
      fprintf(stderr, "usage: air2ir3 [-fc ID=VAL]... [-o OUT.bin] [-r OUT.json] [-nir] [-tile-fallback] [-no-ubo-speculate | -ubo-speculate-all] FUNC.bc\n");
      return 2;
   }

   LLVMContext ctx;
   SMDiagnostic err;
   std::unique_ptr<Module> mod = parseIRFile(in, err, ctx);
   if (!mod) {
      err.print("air2ir3", errs());
      return 1;
   }
   c.mod = mod.get();
   c.dl = &mod->getDataLayout();

   struct fd_dev_id id = { .gpu_id = 506, .chip_id = 0x05000600 };
   const struct fd_dev_info *info = fd_dev_info_raw(&id);
   struct ir3_compiler_options copts = {};
   copts.disable_cache = true;
   struct ir3_compiler *compiler = ir3_compiler_create(NULL, &id, info, &copts);
   const nir_shader_compiler_options *nopts = ir3_get_compiler_options(compiler);

   glsl_type_singleton_init_or_ref();
   nir_shader *nir;
   try {
      c.dump_ll = dump_ll;
      prepare_module(c, *mod);
      nir = build_nir(c, nopts);
   } catch (std::exception &e) {
      fprintf(stderr, "%s: %s\n", in.c_str(), e.what());
      return 3;
   }
   if (dump_nir)
      nir_print_shader(nir, stdout);

   /* same sequence turnip uses for its internal nir_builder shaders */
   nir_assign_io_var_locations(nir, nir_var_shader_in);
   nir_assign_io_var_locations(nir, nir_var_shader_out);
   struct ir3_shader_options options = {};
   options.api_wavesize = IR3_SINGLE_OR_DOUBLE;
   options.real_wavesize = IR3_SINGLE_OR_DOUBLE;
   ir3_finalize_nir(compiler, &options.nir_options, nir);
   /* The A506 has no working half-precision exp2: ir3 turns a 16-bit fexp2 into
    * hexp2 (cat4 opc 11), which returns its operand unchanged on hardware (shader
    * sweep, boot 92: every shader with hexp2 failed, and the reference with
    * exp2(x) = x matched the GPU's pixels exactly). Run it in full precision
    * (cov, exp2, cov). After ir3_finalize_nir, which lowers fpow to fexp2/flog2.
    * hlog2 matched the exact log2 there and stays. */
   NIR_PASS(_, nir, nir_lower_bit_size, a5xx_lower_bit_size, NULL);
   mark_ubo_speculatable(nir, c.ubo_speculate);
   ir3_nir_lower_io(nir);
   if (nir->info.stage == MESA_SHADER_FRAGMENT) {
      /* ir3 sets need_pixlod (SP_FS_CTRL_REG0.PIXLODENABLE: helper pixels run,
       * so dsx/dsy and implicit-LOD sampling see the whole quad) from these
       * info bits, which nir_shader_gather_info computes. Mesa's frontends
       * gather info before the driver sees a shader; this one never did, so
       * every derivative and implicit-LOD sample at a triangle edge saw
       * garbage from the missing lanes (sweep, boot 88). Gather on a clone to
       * take only the two quad-helper bits and leave the rest of info as built. */
      nir_shader *tmp = nir_shader_clone(NULL, nir);
      nir_shader_gather_info(tmp, nir_shader_get_entrypoint(tmp));
      nir->info.fs.needs_coarse_quad_helper_invocations = tmp->info.fs.needs_coarse_quad_helper_invocations;
      nir->info.fs.needs_full_quad_helper_invocations = tmp->info.fs.needs_full_quad_helper_invocations;
      ralloc_free(tmp);
   }
   if (dump_nir)
      nir_print_shader(nir, stdout);
   struct ir3_shader *sh = ir3_shader_from_nir(compiler, nir, &options);
   struct ir3_shader_key key = {};
   struct ir3_shader_variant *v = ir3_shader_get_variant(sh, &key, false, false, NULL, NULL);
   if (!v || !v->bin) {
      fprintf(stderr, "%s: ir3 compilation failed\n", in.c_str());
      return 4;
   }
   struct isa_decode_options dopts = {};
   dopts.gpu_id = 506;
   dopts.show_errors = true;
   dopts.branch_labels = true;
   ir3_isa_disasm(v->bin, v->info.sizedwords * 4, stdout, &dopts);
   printf("; %s: stage=%s instrs=%u dwords=%u max_reg=%d max_half_reg=%d constlen=%u\n", in.c_str(),
          mesa_shader_stage_name(c.stage), v->info.instrs_count, v->info.sizedwords, v->info.max_reg,
          v->info.max_half_reg, v->constlen);
   if (!out_bin.empty()) {
      FILE *f = fopen(out_bin.c_str(), "wb");
      if (!f || fwrite(v->bin, 4, v->info.sizedwords, f) != v->info.sizedwords || fclose(f)) {
         perror(out_bin.c_str());
         return 1;
      }
   }
   if (!out_json.empty()) {
      /* what a command-stream builder needs besides the code: register
       * assignment of inputs/outputs and which UBO ranges ir3 pushed into
       * the const file (the driver uploads those before the draw) */
      char buf[1024];
      for (unsigned i = 0; i < v->inputs_count; i++) {
         snprintf(buf, sizeof buf, "{\"hw_input\":%u,\"slot\":%u,\"regid\":%u,\"compmask\":%u,\"inloc\":%u,\"sysval\":%d,"
                  "\"bary\":%d,\"flat\":%d,\"rasterflat\":%d,\"half\":%d}",
                  i, v->inputs[i].slot, v->inputs[i].regid, v->inputs[i].compmask, v->inputs[i].inloc,
                  (int)v->inputs[i].sysval, (int)v->inputs[i].bary, (int)v->inputs[i].flat,
                  (int)v->inputs[i].rasterflat, (int)v->inputs[i].half);
         jadd(c, buf);
      }
      for (unsigned i = 0; i < v->outputs_count; i++) {
         snprintf(buf, sizeof buf, "{\"hw_output\":%u,\"slot\":%u,\"regid\":%u,\"half\":%d}", i,
                  v->outputs[i].slot, v->outputs[i].regid, (int)v->outputs[i].half);
         jadd(c, buf);
      }
      const struct ir3_const_state *cs = ir3_const_state(v);
      for (unsigned i = 0; i < cs->ubo_state.num_enabled; i++) {
         const struct ir3_ubo_range *r = &cs->ubo_state.range[i];
         snprintf(buf, sizeof buf, "{\"ubo_push\":%u,\"block\":%u,\"start\":%u,\"end\":%u,\"const_offset\":%u}", i,
                  r->ubo.block, r->start, r->end, r->offset);
         jadd(c, buf);
      }
      if (v->imm_state.count) {
         /* immediates live after the driver consts at vec4 max_const_offset */
         std::string im = "{\"immediates_at_vec4\":" + std::to_string(cs->allocs.max_const_offset_vec4) + ",\"values\":[";
         for (unsigned i = 0; i < v->imm_state.count; i++) {
            snprintf(buf, sizeof buf, "%s\"0x%08x\"", i ? "," : "", v->imm_state.values[i]);
            im += buf;
         }
         jadd(c, im + "]}");
      }
      /* const file layout ir3 chose (driver params, UBO pointers, ...),
       * besides the pushed UBO ranges and immediates above */
      for (unsigned t = 0; t < IR3_CONST_ALLOC_MAX; t++) {
         const struct ir3_const_allocation *a = &cs->allocs.consts[t];
         if (!a->size_vec4)
            continue;
         snprintf(buf, sizeof buf, "{\"const_alloc\":%u,\"offset_vec4\":%u,\"size_vec4\":%u}", t, a->offset_vec4,
                  a->size_vec4);
         jadd(c, buf);
      }
      /* everything else a command-stream builder needs (ir3_shader_variant) */
      std::string hw;
      snprintf(buf, sizeof buf,
               "{\"instrs\":%u,\"instrlen\":%u,\"max_half_reg\":%d,\"branchstack\":%u,\"double_threadsize\":%d,"
               "\"need_pixlod\":%d,\"need_full_quad\":%d,\"has_kill\":%d,\"no_earlyz\":%d,\"has_ssbo\":%d,",
               v->info.instrs_count, v->instrlen, v->info.max_half_reg, v->branchstack,
               (int)v->info.double_threadsize, (int)v->need_pixlod, (int)v->need_full_quad, (int)v->has_kill,
               (int)v->no_earlyz, (int)v->has_ssbo);
      hw += buf;
      snprintf(buf, sizeof buf,
               "\"pvtmem_size\":%u,\"shared_size\":%u,\"total_in\":%u,\"num_samp\":%d,\"need_driver_params\":%d,"
               "\"frag_face\":%d,\"fragcoord_compmask\":%u,\"mergedregs\":%d,\"constant_data_size\":%u,"
               "\"num_ubos\":%u,\"num_driver_params\":%u,\"max_const_offset_vec4\":%u,\"image_num_tex\":%u,\"image_tex_base\":%u,\"fb_fetch_tex\":%d}",
               v->pvtmem_size, v->shared_size, v->total_in, v->num_samp, (int)v->need_driver_params,
               (int)v->frag_face, v->fragcoord_compmask, (int)v->mergedregs, v->constant_data_size, cs->num_ubos,
               cs->num_driver_params, cs->allocs.max_const_offset_vec4, v->image_mapping.num_tex, v->image_mapping.tex_base, c.fb_fetch_tex);
      hw += buf;
      FILE *f = fopen(out_json.c_str(), "w");
      fprintf(f, "{\"function\":\"%s\",\"stage\":\"%s\",\"dwords\":%u,\"max_reg\":%d,\"constlen\":%u,\"hw\":%s,\"bindings\":[\n%s\n]}\n",
              c.fn->getName().str().c_str(), mesa_shader_stage_name(c.stage), v->info.sizedwords,
              v->info.max_reg, v->constlen, hw.c_str(), c.json.c_str());
      fclose(f);
   }
   return 0;
}
