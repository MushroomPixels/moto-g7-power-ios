// SPDX-License-Identifier: MIT
//
// airref: CPU reference renderer for GPU milestone M7.
//
//   airref SCENE VS.bc FS.bc OUT.h NAME
//
// Runs the SAME AIR (Metal LLVM bitcode) vertex and fragment functions that
// tools/metalsh/air2ir3 compiles for the Adreno, on the host CPU through
// LLVM's ORC JIT, for every vertex and every covered pixel centre of a small
// target, and writes the expected RGBA8 image as a C header (NAME selects the
// array name m7_expect_NAME). SCENE comes from tools/oceangpu/gen-pipe.py and
// holds exactly the bytes the GPU stream uses (vertex buffer, constant
// buffers, texture).
//
// What is ours and what is the shader's:
//  - the vertex and fragment functions are the unmodified AIR modules, except:
//    fast-math flags are removed (an IEEE-exact evaluation is one of the
//    results fast math allows) and the target triple / data layout become the
//    host's;
//  - the air.* intrinsics the functions call get small bodies here (IR, or a
//    call into C for texture sampling); unknown ones are an error;
//  - the fixed-function parts are ours: vertex fetch (format conversion as
//    the A5xx VFD / Metal vertex descriptor does), viewport transform,
//    rasterisation at pixel centres, perspective-correct interpolation,
//    conversion to the declared input types (half inputs are rounded to
//    half), nearest / clamp-to-edge sampling of level 0, the RGBA8_UNORM
//    store (clamp, x 255, round to nearest even).
// Pixels whose centre lies exactly on an edge, and texture coordinates that
// land within 1/64 texel of a nearest-filter boundary, are reported: there
// the GPU's fixed-point rasteriser / texture unit could pick differently.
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

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace llvm;

[[noreturn]] static void
die(const std::string &m)
{
   fprintf(stderr, "airref: %s\n", m.c_str());
   exit(1);
}

// ---------------------------------------------------------------- scene
struct Tex {
   int w, h, pitch;
   const uint8_t *data;
};
struct Smp {
   int nearest_clamp;
};
struct Scene {
   int W = 0, H = 0;
   uint32_t sentinel = 0;
   double vp[6] = {};
   int stride = 0, nvert = 0;
   std::vector<uint8_t> vbuf;
   std::map<int, std::pair<int, std::string>> attrs;          // location -> offset, format
   std::map<std::string, std::map<int, std::vector<uint8_t>>> bufs;   // stage -> index -> bytes
   std::map<std::string, std::map<int, std::vector<uint8_t>>> texdata;
   std::map<std::string, std::map<int, Tex>> tex;
   std::map<std::string, std::map<int, Smp>> smp;
};

static std::vector<uint8_t>
hexwords(std::istringstream &in)
{
   std::vector<uint8_t> out;
   std::string w;
   while (in >> w) {
      uint32_t v = (uint32_t)strtoul(w.c_str(), nullptr, 16);
      for (int i = 0; i < 4; i++)
         out.push_back((uint8_t)(v >> (8 * i)));
   }
   return out;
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
      if (k == "target") {
         std::string sen;
         in >> s.W >> s.H >> sen;
         s.sentinel = (uint32_t)strtoul(sen.c_str(), nullptr, 16);
      } else if (k == "viewport") {
         for (double &d : s.vp)
            in >> d;
      } else if (k == "vbuf") {
         in >> s.stride >> s.nvert;
         s.vbuf = hexwords(in);
      } else if (k == "attr") {
         int loc, off;
         std::string fmt;
         in >> loc >> off >> fmt;
         s.attrs[loc] = {off, fmt};
      } else if (k == "buffer") {
         std::string st;
         int idx;
         in >> st >> idx;
         s.bufs[st][idx] = hexwords(in);
      } else if (k == "texture") {
         std::string st;
         int idx, w, h, pitch;
         in >> st >> idx >> w >> h >> pitch;
         s.texdata[st][idx] = hexwords(in);
         s.tex[st][idx] = Tex{w, h, pitch, s.texdata[st][idx].data()};
      } else if (k == "sampler") {
         std::string st, kind;
         int idx;
         in >> st >> idx >> kind;
         if (kind != "nearest_clamp")
            die("sampler kind " + kind + " not implemented");
         s.smp[st][idx] = Smp{1};
      } else if (k == "draw") {
         int n;
         in >> n;
         if (n != s.nvert || n != 3)
            die("one triangle per scene");
      } else {
         die("scene: unknown line " + line);
      }
   }
   return s;
}

// ---------------------------------------------------------------- helpers called from JIT code
static double g_min_margin = 1e9;      // distance of a nearest-sample coordinate from a texel edge
static unsigned g_samples;

extern "C" void
airref_sample_2d(const Tex *t, const Smp *s, float u, float v, float *out)
{
   (void)s;
   g_samples++;
   double fu = (double)u * t->w, fv = (double)v * t->h;
   for (double c : {fu, fv}) {
      double m = fabs(c - nearbyint(c));
      if (m < g_min_margin)
         g_min_margin = m;
   }
   int x = (int)floor(fu), y = (int)floor(fv);
   x = x < 0 ? 0 : x >= t->w ? t->w - 1 : x;        // clamp to edge
   y = y < 0 ? 0 : y >= t->h ? t->h - 1 : y;
   const uint8_t *p = t->data + (size_t)y * t->pitch + 4 * x;
   for (int i = 0; i < 4; i++)
      out[i] = (float)p[i] / 255.0f;
}

static uint16_t
f2h(double x)
{
   APFloat f((float)x);      // via float, as a float-interpolating GPU rounds
   bool lost;
   f.convert(APFloat::IEEEhalf(), APFloat::rmNearestTiesToEven, &lost);
   return (uint16_t)f.bitcastToAPInt().getZExtValue();
}

static float
h2f(uint16_t h)
{
   APFloat f(APFloat::IEEEhalf(), APInt(16, h));
   bool lost;
   f.convert(APFloat::IEEEsingle(), APFloat::rmNearestTiesToEven, &lost);
   return f.convertToFloat();
}

// ---------------------------------------------------------------- module preparation
struct ArgInfo {
   std::string kind, name;       // air.vertex_input / air.buffer / ... ; varying name for fragment inputs
   int loc = -1;
   bool unused = false;
   std::vector<std::string> quals;
   Type *ty = nullptr;
};
struct OutInfo {
   std::string kind, name;       // air.position / air.vertex_output / air.render_target
   int rt = -1;
   Type *ty = nullptr;
};
struct Stage {
   std::string stage;            // "vs" / "fs"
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
   auto *c = mdconst::dyn_extract_or_null<ConstantInt>(n->getOperand(i));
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
      unsigned no = (unsigned)mdint(a, 0);
      if (no != i)
         die("argument metadata out of order");
      ai.kind = mdstr(a, 1);
      for (unsigned k = 2; k < a->getNumOperands(); k++) {
         std::string t = mdstr(a, k);
         if (t == "air.location_index")
            ai.loc = (int)mdint(a, k + 1);
         else if (t == "air.arg_unused")
            ai.unused = true;
         else if (t == "air.center" || t == "air.centroid" || t == "air.sample" || t == "air.perspective" ||
                  t == "air.no_perspective" || t == "air.flat")
            ai.quals.push_back(t);
      }
      if (ai.kind == "air.fragment_input")
         ai.name = mdstr(a, 2);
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
         die("predicated outputs (function constants) are not handled; use a specialised function");
      oi.ty = isa<StructType>(rt) ? rt->getStructElementType(i) : rt;
      s.outs.push_back(oi);
   }
   return s;
}

static void
strip_fast_math(Module &M)
{
   for (Function &F : M) {
      for (const char *a : {"unsafe-fp-math", "no-infs-fp-math", "no-nans-fp-math", "no-signed-zeros-fp-math",
                            "less-precise-fpmad", "approx-func-fp-math"})
         F.removeFnAttr(a);
      for (BasicBlock &B : F)
         for (Instruction &I : B)
            if (isa<FPMathOperator>(&I))
               I.copyFastMathFlags(FastMathFlags());
   }
}

// bodies for the air.* functions the shader calls
static void
implement_air(Module &M)
{
   LLVMContext &C = M.getContext();
   Type *f32 = Type::getFloatTy(C);
   PointerType *p0 = PointerType::get(C, 0);
   FunctionCallee sample = M.getOrInsertFunction(
      "airref_sample_2d", FunctionType::get(Type::getVoidTy(C), {p0, p0, f32, f32, p0}, false));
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
      if ((op == "fmax" || op == "max") && fp) {
         r = b.CreateBinaryIntrinsic(Intrinsic::maxnum, arg(0), arg(1));
      } else if ((op == "fmin" || op == "min") && fp) {
         r = b.CreateBinaryIntrinsic(Intrinsic::minnum, arg(0), arg(1));
      } else if (op == "max" || op == "min") {
         bool s = name.find(".s.") != std::string::npos;
         Intrinsic::ID id = op == "max" ? (s ? Intrinsic::smax : Intrinsic::umax)
                                        : (s ? Intrinsic::smin : Intrinsic::umin);
         r = b.CreateBinaryIntrinsic(id, arg(0), arg(1));
      } else if (op == "mix") {      // x + (y - x) * a
         r = b.CreateFAdd(arg(0), b.CreateFMul(b.CreateFSub(arg(1), arg(0)), arg(2)));
      } else if (op == "saturate") {
         r = b.CreateBinaryIntrinsic(Intrinsic::minnum,
                                     b.CreateBinaryIntrinsic(Intrinsic::maxnum, arg(0), ConstantFP::get(rt, 0.0)),
                                     ConstantFP::get(rt, 1.0));
      } else if (op == "clamp" && fp) {
         r = b.CreateBinaryIntrinsic(Intrinsic::minnum, b.CreateBinaryIntrinsic(Intrinsic::maxnum, arg(0), arg(1)),
                                     arg(2));
      } else if (op == "fabs") {
         r = b.CreateUnaryIntrinsic(Intrinsic::fabs, arg(0));
      } else if (op == "floor" || op == "ceil" || op == "trunc" || op == "sqrt" || op == "rint" || op == "exp2" ||
                 op == "log2" || op == "sin" || op == "cos") {
         static const std::map<std::string, Intrinsic::ID> ids = {
            {"floor", Intrinsic::floor}, {"ceil", Intrinsic::ceil}, {"trunc", Intrinsic::trunc},
            {"sqrt", Intrinsic::sqrt},   {"rint", Intrinsic::rint}, {"exp2", Intrinsic::exp2},
            {"log2", Intrinsic::log2},   {"sin", Intrinsic::sin},   {"cos", Intrinsic::cos}};
         r = b.CreateUnaryIntrinsic(ids.at(op), arg(0));
      } else if (op == "rsqrt") {
         r = b.CreateFDiv(ConstantFP::get(rt, 1.0), b.CreateUnaryIntrinsic(Intrinsic::sqrt, arg(0)));
      } else if (op == "fract") {
         r = b.CreateFSub(arg(0), b.CreateUnaryIntrinsic(Intrinsic::floor, arg(0)));
      } else if (op == "dot") {
         auto *vt = cast<FixedVectorType>(arg(0)->getType());
         for (unsigned i = 0; i < vt->getNumElements(); i++) {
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
         if (rt->isFPOrFPVectorTy() && st->isFPOrFPVectorTy())
            r = b.CreateFPCast(x, rt);
         else if (rt->isFPOrFPVectorTy())
            r = p[4] == "s" ? b.CreateSIToFP(x, rt) : b.CreateUIToFP(x, rt);
         else if (st->isFPOrFPVectorTy())
            r = p[2] == "s" ? b.CreateFPToSI(x, rt) : b.CreateFPToUI(x, rt);
         else
            r = b.CreateIntCast(x, rt, p[4] == "s");
      } else if (op == "sample_texture_2d") {
         // { <4 x T>, i8 } (tex, smp, float2 coord, i1, int2 offset, i1 lod_is_level, float lod, float min_lod, i32)
         // level 0 only (single-level textures), so bias / lod do not matter; offset must be zero
         for (User *u : F.users()) {
            auto *cb = dyn_cast<CallBase>(u);
            auto *off = cb ? dyn_cast<Constant>(cb->getArgOperand(4)) : nullptr;
            if (!off || !off->isNullValue())
               die(name + ": non-zero texel offset not implemented");
         }
         Value *out = b.CreateAlloca(FixedVectorType::get(f32, 4));      // 16-byte aligned
         Value *tex = b.CreateAddrSpaceCast(arg(0), p0), *smp = b.CreateAddrSpaceCast(arg(1), p0);
         b.CreateCall(sample, {tex, smp, b.CreateExtractElement(arg(2), (uint64_t)0),
                               b.CreateExtractElement(arg(2), (uint64_t)1), out});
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
      b.CreateRet(r);
      F.setLinkage(GlobalValue::InternalLinkage);
   }
   if (!missing.empty()) {
      std::string m = "air functions without a CPU implementation:";
      for (auto &x : missing)
         m += " " + x;
      die(m);
   }
}

// void <wrapper>(ptr args, ptr ret): argument i at args + 32 i, output k at ret + 32 k
static void
make_wrapper(Module &M, Stage &s)
{
   LLVMContext &C = M.getContext();
   PointerType *p0 = PointerType::get(C, 0);
   s.wrapper = "airref_wrap_" + s.stage;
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
   unsigned n = isa<StructType>(rt) ? rt->getStructNumElements() : 1;
   for (unsigned k = 0; k < n; k++) {
      Value *v = isa<StructType>(rt) ? b.CreateExtractValue(r, k) : r;
      b.CreateAlignedStore(v, b.CreateConstGEP1_32(Type::getInt8Ty(C), w->getArg(1), 32 * k), Align(16));
   }
   b.CreateRetVoid();
}

// ---------------------------------------------------------------- value marshalling
struct alignas(32) Slot {
   uint8_t b[32];
};

static unsigned
nelem(Type *t)
{
   auto *v = dyn_cast<FixedVectorType>(t);
   return v ? v->getNumElements() : 1;
}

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
   for (unsigned i = 0; i < nelem(t); i++) {
      if (e->isFloatTy()) {
         float f;
         memcpy(&f, s.b + 4 * i, 4);
         x[i] = f;
      } else if (e->isHalfTy()) {
         uint16_t h;
         memcpy(&h, s.b + 2 * i, 2);
         x[i] = h2f(h);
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

static void
bind_resources(const Stage &st, Scene &sc, std::vector<Slot> &a)
{
   for (unsigned i = 0; i < st.args.size(); i++) {
      const ArgInfo &ai = st.args[i];
      if (ai.kind == "air.buffer") {
         auto &m = sc.bufs[st.stage];
         auto it = m.find(ai.loc);
         if (it != m.end()) {
            it->second.resize(65536);      // reads past the bound size see zeroes
            putptr(a[i], it->second.data());
         } else {
            if (!ai.unused)
               fprintf(stderr, "airref: warning: %s buffer %d not bound, using zeroes\n", st.stage.c_str(), ai.loc);
            putptr(a[i], g_zero.data());
         }
      } else if (ai.kind == "air.texture") {
         if (!sc.tex[st.stage].count(ai.loc))
            die(st.stage + ": texture " + std::to_string(ai.loc) + " not bound");
         putptr(a[i], &sc.tex[st.stage][ai.loc]);
      } else if (ai.kind == "air.sampler") {
         if (!sc.smp[st.stage].count(ai.loc))
            die(st.stage + ": sampler " + std::to_string(ai.loc) + " not bound");
         putptr(a[i], &sc.smp[st.stage][ai.loc]);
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
      return;          // not in the vertex descriptor: (0, 0, 0, 1)
   const uint8_t *p = sc.vbuf.data() + (size_t)vtx * sc.stride + it->second.first;
   const std::string &f = it->second.second;
   if (f == "f32x4" || f == "f32x2") {
      int n = f == "f32x4" ? 4 : 2;
      for (int i = 0; i < n; i++) {
         float v;
         memcpy(&v, p + 4 * i, 4);
         x[i] = v;
      }
   } else if (f == "unorm8x4") {
      for (int i = 0; i < 4; i++)
         x[i] = (double)((float)p[i] / 255.0f);
   } else {
      die("vertex format " + f);
   }
}

static uint8_t
unorm8(double v)
{
   float f = (float)v;
   f = f < 0 ? 0 : f > 1 ? 1 : f;
   return (uint8_t)nearbyintf(f * 255.0f);
}

// ---------------------------------------------------------------- main
int
main(int argc, char **argv)
{
   if (argc != 6)
      die("usage: airref SCENE VS.bc FS.bc OUT.h NAME");
   Scene sc = load_scene(argv[1]);
   InitializeNativeTarget();
   InitializeNativeTargetAsmPrinter();

   auto ctxp = std::make_unique<LLVMContext>();
   LLVMContext &C = *ctxp;
   SMDiagnostic err;
   std::unique_ptr<Module> mv = parseIRFile(argv[2], err, C), mf = parseIRFile(argv[3], err, C);
   if (!mv || !mf) {
      err.print("airref", errs());
      return 1;
   }
   Stage vs = parse_stage(*mv, "air.vertex", "vs"), fs = parse_stage(*mf, "air.fragment", "fs");

   auto jtmb = orc::JITTargetMachineBuilder::detectHost();
   if (!jtmb)
      die(toString(jtmb.takeError()));
   auto dl = jtmb->getDefaultDataLayoutForTarget();
   if (!dl)
      die(toString(dl.takeError()));
   for (Module *m : {mv.get(), mf.get()}) {
      if (m->getNamedMetadata("air.function_constants"))
         die("module has function constants; use a pre-specialised function");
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
   syms[J.mangleAndIntern("airref_sample_2d")] = {orc::ExecutorAddr::fromPtr(&airref_sample_2d),
                                                   JITSymbolFlags::Exported | JITSymbolFlags::Callable};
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
   std::vector<Slot> va(vs.args.size()), vr(vs.outs.size());
   bind_resources(vs, sc, va);
   double pos[3][4], win[3][3];
   std::map<std::string, std::vector<std::array<double, 4>>> vary;    // name -> per-vertex value
   for (int v = 0; v < 3; v++) {
      for (unsigned i = 0; i < vs.args.size(); i++) {
         const ArgInfo &ai = vs.args[i];
         if (ai.kind == "air.vertex_input") {
            double x[4];
            fetch(sc, v, ai.loc, x);
            put(va[i], ai.ty, x);
         } else if (ai.kind == "air.vertex_id") {
            die("vertex_id input not implemented");
         } else if (ai.kind != "air.buffer" && ai.kind != "air.texture" && ai.kind != "air.sampler") {
            die("vertex argument kind " + ai.kind);
         }
      }
      run_vs(va.data(), vr.data());
      for (unsigned k = 0; k < vs.outs.size(); k++) {
         double x[4];
         get(vr[k], vs.outs[k].ty, x);
         if (vs.outs[k].kind == "air.position")
            memcpy(pos[v], x, sizeof x);
         else if (vs.outs[k].kind == "air.vertex_output")
            vary[vs.outs[k].name].push_back({x[0], x[1], x[2], x[3]});
      }
      const double w = pos[v][3];
      for (int c = 0; c < 3; c++)
         if (!(fabs(pos[v][c]) <= w))
            die("vertex outside the clip volume (no clipper here)");
      win[v][0] = pos[v][0] / w * sc.vp[1] + sc.vp[0];
      win[v][1] = pos[v][1] / w * sc.vp[3] + sc.vp[2];
      win[v][2] = pos[v][2] / w * sc.vp[5] + sc.vp[4];
      printf("airref: vertex %d: clip (%g, %g, %g, %g) -> window (%g, %g)\n", v, pos[v][0], pos[v][1], pos[v][2],
             pos[v][3], win[v][0], win[v][1]);
   }

   // ---- pixels
   std::vector<Slot> fa(fs.args.size()), fr(fs.outs.size());
   bind_resources(fs, sc, fa);
   int rt_out = -1;
   for (unsigned k = 0; k < fs.outs.size(); k++)
      if (fs.outs[k].kind == "air.render_target" && fs.outs[k].rt == 0)
         rt_out = (int)k;
   if (rt_out < 0)
      die("fragment function writes no color(0)");
   for (auto &ai : fs.args)
      if (ai.kind == "air.fragment_input") {
         if (!vary.count(ai.name))
            die("varying " + ai.name + " not written by the vertex function");
         for (auto &q : ai.quals)
            if (q != "air.center" && q != "air.perspective")
               die("interpolation " + q + " not implemented");
      }
   auto edge = [](const double *a, const double *b, double px, double py) {
      return (b[0] - a[0]) * (py - a[1]) - (b[1] - a[1]) * (px - a[0]);
   };
   double area = edge(win[0], win[1], win[2][0], win[2][1]);
   std::vector<uint32_t> img((size_t)sc.W * sc.H, sc.sentinel);
   unsigned covered = 0, ambiguous = 0;
   for (int y = 0; y < sc.H; y++)
      for (int x = 0; x < sc.W; x++) {
         double px = x + 0.5, py = y + 0.5;
         double e0 = edge(win[1], win[2], px, py), e1 = edge(win[2], win[0], px, py),
                e2 = edge(win[0], win[1], px, py);
         if (e0 == 0 || e1 == 0 || e2 == 0) {
            ambiguous++;
            continue;
         }
         bool in = area > 0 ? (e0 > 0 && e1 > 0 && e2 > 0) : (e0 < 0 && e1 < 0 && e2 < 0);
         if (!in)
            continue;
         covered++;
         double b[3] = {e0 / area, e1 / area, e2 / area}, pw[3], sw = 0;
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
               v[3] = b[0] / pos[0][3] + b[1] / pos[1][3] + b[2] / pos[2][3];     // 1/w
               put(fa[i], ai.ty, v);
            } else if (ai.kind == "air.fragment_input") {
               auto &vv = vary[ai.name];
               for (int c = 0; c < 4; c++)
                  v[c] = pw[0] * vv[0][c] + pw[1] * vv[1][c] + pw[2] * vv[2][c];
               put(fa[i], ai.ty, v);
            } else if (ai.kind != "air.buffer" && ai.kind != "air.texture" && ai.kind != "air.sampler") {
               die("fragment argument kind " + ai.kind);
            }
         }
         run_fs(fa.data(), fr.data());
         double c[4];
         get(fr[rt_out], fs.outs[rt_out].ty, c);
         img[(size_t)y * sc.W + x] = (uint32_t)unorm8(c[0]) | (uint32_t)unorm8(c[1]) << 8 |
                                     (uint32_t)unorm8(c[2]) << 16 | (uint32_t)unorm8(c[3]) << 24;
      }

   printf("airref: %s: %u of %d pixels covered, %u pixel centres exactly on an edge%s\n", argv[5], covered,
          sc.W * sc.H, ambiguous, ambiguous ? " (AMBIGUOUS: move the vertices)" : "");
   if (g_samples)
      printf("airref: %u texture samples, closest to a texel edge: %.4f texel%s\n", g_samples, g_min_margin,
             g_min_margin < 1.0 / 64 ? " (TOO CLOSE for nearest filtering)" : "");
   static const char ramp[] = " .:-=+*#%@";
   for (int y = 0; y < sc.H; y += 2) {
      std::string l;
      for (int x = 0; x < sc.W; x++) {
         uint32_t p = img[(size_t)y * sc.W + x];
         if (p == sc.sentinel) {
            l += '_';
            continue;
         }
         unsigned lum = ((p & 0xff) * 3 + ((p >> 8) & 0xff) * 6 + ((p >> 16) & 0xff)) / 10;
         l += ramp[lum * 9 / 255];
      }
      printf("airref |%s|\n", l.c_str());
   }
   FILE *o = fopen(argv[4], "w");
   if (!o)
      die(std::string("cannot write ") + argv[4]);
   fprintf(o, "/* generated by tools/oceangpu/airref from %s + %s (LLVM JIT of the AIR); do not edit */\n",
           argv[2], argv[3]);
   fprintf(o, "/* RGBA8, R in the low byte; 0x%08x = not covered */\n", sc.sentinel);
   fprintf(o, "#define M7_EXPECT_%s_COVERED %u\n", argv[5], covered);
   fprintf(o, "static const uint32_t m7_expect_%s[%d] = {\n", argv[5], sc.W * sc.H);
   for (size_t i = 0; i < img.size(); i += 8) {
      fprintf(o, "\t");
      for (size_t k = i; k < i + 8 && k < img.size(); k++)
         fprintf(o, "0x%08x,%s", img[k], k + 1 < i + 8 ? " " : "");
      fprintf(o, "\n");
   }
   fprintf(o, "};\n");
   fclose(o);
   return ambiguous || (g_samples && g_min_margin < 1.0 / 64) ? 2 : 0;
}
