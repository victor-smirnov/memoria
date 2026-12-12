// Copyright 2026 Ralph Montague
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// The JIT of push fragments (docs/sql-engine-design.md, 9.1): a chain of
// filter, project, extend and lookup compiled through LLVM's C API into one
// function per fragment; rows are `Value` arrays on its stack; what the code
// does not compile natively it asks the interpreter (`rt_eval`).

#include "engine.hpp"
#include "relation.hpp"

#include <mutex>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>

#if MEMORIA_SQL_JIT
#include <llvm-c/Analysis.h>
#include <llvm-c/Core.h>
#include <llvm-c/Error.h>
#include <llvm-c/LLJIT.h>
#include <llvm-c/Orc.h>
#include <llvm-c/Target.h>
#include <llvm-c/TargetMachine.h>
#include <llvm-c/Transforms/PassBuilder.h>
#endif

namespace memoria::sql {

JitMode jit_mode_from_env() noexcept
{
    if (!jit_available()) return JitMode::off;
    const char* v = std::getenv("MEMORIA_SQL_JIT");
    if (!v) return JitMode::auto_;
    const std::string_view s = v;
    if (s == "off" || s == "0") return JitMode::off;
    if (s == "on" || s == "1") return JitMode::on;
    return JitMode::auto_;
}

#if !MEMORIA_SQL_JIT

struct JitFragment {};
bool jit_available() noexcept { return false; }
bool jit_compile(Plan&) { return false; }
bool jit_compile(std::span<Plan* const>) { return false; }
Expected<bool> jit_run(const Plan& p, Ctx& ctx, const Sink& sink)
{
    (void)p; (void)ctx; (void)sink;
    return sql_error("XX000", "the JIT is not in this build");
}

#else

namespace {

using ErrT = std::remove_cvref_t<decltype(std::declval<Expected<bool>>().error())>;

// What the compiled code sees of the interpreter.
struct Env {
    Ctx* ctx;
    const Sink* sink;
    std::optional<ErrT> err;
};

// A lookup's walk (J4).
struct Probe {
    const Plan* p;
    const Relation* rel;
    const RowIndex* ix;
    const Value* key;
    size_t lo, hi, r;
    uint64_t h;
    uint32_t e;
    uint8_t mask;
    bool scan;
};

bool probe_row_ok(const Probe* st, uint32_t row) noexcept
{
    const Rows& rows = st->rel->rows();
    const Plan& p = *st->p;
    if (!st->scan) {
        for (size_t i = 0; i < p.key_cols.size(); i++) {
            if (!rows.cell_is(row, p.key_cols[i], st->key[i])) return false;
        }
    }
    for (auto [a, b]: p.equal) {
        if (!same(rows.cell(row, a), rows.cell(row, b))) return false;
    }
    return true;
}

extern "C" {

int32_t rt_probe_open(Env*, const Plan* p, const Value* key, Probe* st)
{
    Relation& rel = *p->rel;
    st->p = p;
    st->rel = &rel;
    st->key = key;
    st->lo = p->delta ? rel.mark : 0;
    st->hi = rel.hi;
    st->mask = p->view == LookupView::old ? Relation::OLD : Relation::NEW;
    st->scan = p->key_cols.empty();
    if (st->scan) {
        st->r = st->lo;
        return 1;
    }
    // The index's number, found once per plan (9.1).
    if (p->index_slot < 0) p->index_slot = int64_t(rel.slot_of(p->key_cols));
    st->ix = &rel.index_at(size_t(p->index_slot), st->hi);
    st->h = hash_values(RowRef(key, p->key_cols.size()));
    st->e = st->ix->first(st->h);
    return 1;
}

int64_t rt_probe_next(Probe* st)
{
    if (st->scan) {
        while (st->r < st->hi) {
            const uint32_t r = uint32_t(st->r++);
            if (!(st->rel->flags(r) & st->mask)) continue;
            if (st->p->equal.empty() || probe_row_ok(st, r)) return r;
        }
        return -1;
    }
    while (st->e != RowIndex::NONE) {
        const uint32_t e = st->e;
        st->e = st->ix->next(e);
        if (st->ix->hash_at(e) != st->h) continue;
        const uint32_t row = st->ix->row_at(e);
        if (row < st->lo || row >= st->hi || !(st->rel->flags(row) & st->mask)) continue;
        if (probe_row_ok(st, row)) return row;
    }
    return -1;
}

int32_t rt_probe_any(Env* env, const Plan* p, const Value* key)
{
    Probe st;
    rt_probe_open(env, p, key, &st);
    return rt_probe_next(&st) >= 0;
}

void rt_cell(const Rows* rows, uint64_t row, uint32_t col, Value* out)
{
    *out = rows->cell(row, col);
}

const uint64_t* rt_words(const Rows* rows, uint64_t row)
{
    return rows->row_words(row);
}

int32_t rt_eval(Env* env, const BExpr* e, const Value* row, uint64_t n, Value* out)
{
    auto r = eval(*e, RowRef(row, n), *env->ctx);
    if (!r) {
        env->err.emplace(std::move(r).error());
        return 2;
    }
    *out = *r;
    return 1;
}

const Value* rt_param(Env* env, uint32_t i)
{
    return &env->ctx->params[i];
}

int32_t rt_sink(Env* env, const Value* row, uint64_t n)
{
    auto r = (*env->sink)(RowRef(row, n));
    if (!r) {
        env->err.emplace(std::move(r).error());
        return 2;
    }
    return *r ? 1 : 0;
}

}

// ---- the process's JIT

struct Jit {
    // One JIT for the process: a compile (its context, its counter) and a
    // code's removal hold this (Q-R10: databases on two threads compiling at
    // once crashed in LLVM). Recursive: a compile that fails drops its code.
    std::recursive_mutex mutex;
    LLVMOrcLLJITRef jit{};
    LLVMOrcThreadSafeContextRef tsc{};
    LLVMTargetMachineRef tm{};
    uint64_t next_id{};
    bool ok{};

    Jit()
    {
        LLVMInitializeNativeTarget();
        LLVMInitializeNativeAsmPrinter();
        tsc = LLVMOrcCreateNewThreadSafeContext();
        char* triple = LLVMGetDefaultTargetTriple();
        LLVMTargetRef target{};
        char* msg{};
        if (LLVMGetTargetFromTriple(triple, &target, &msg)) {
            LLVMDisposeMessage(msg);
            LLVMDisposeMessage(triple);
            return;
        }
        char* cpu = LLVMGetHostCPUName();
        char* features = LLVMGetHostCPUFeatures();
        tm = LLVMCreateTargetMachine(target, triple, cpu, features, LLVMCodeGenLevelDefault, LLVMRelocDefault,
                                     LLVMCodeModelJITDefault);
        // The code generator's level: the fragments are calls into the
        // runtime and short arithmetic, codegen is most of the compile time.
        const char* lv = std::getenv("MEMORIA_SQL_JIT_CG");
        const LLVMCodeGenOptLevel level = !lv || lv[0] == '0' ? LLVMCodeGenLevelNone
                                        : lv[0] == '2' ? LLVMCodeGenLevelDefault : LLVMCodeGenLevelLess;
        LLVMTargetMachineRef jtm = LLVMCreateTargetMachine(target, triple, cpu, features, level, LLVMRelocDefault,
                                                           LLVMCodeModelJITDefault);
        LLVMDisposeMessage(cpu);
        LLVMDisposeMessage(features);
        LLVMDisposeMessage(triple);
        if (!tm || !jtm) return;
        LLVMOrcLLJITBuilderRef jb = LLVMOrcCreateLLJITBuilder();
        LLVMOrcLLJITBuilderSetJITTargetMachineBuilder(jb, LLVMOrcJITTargetMachineBuilderCreateFromTargetMachine(jtm));
        if (LLVMErrorRef e = LLVMOrcCreateLLJIT(&jit, jb)) {
            char* m = LLVMGetErrorMessage(e);
            LLVMDisposeErrorMessage(m);
            return;
        }
        ok = true;
    }
};

Jit& the_jit()
{
    static Jit* j = new Jit();   // never destroyed: code may run at exit
    return *j;
}

}

// The code of one jit_compile: freed when the last fragment goes.
struct JitCode {
    LLVMOrcResourceTrackerRef rt{};
    ~JitCode()
    {
        if (rt) {
            std::lock_guard lock(the_jit().mutex);
            if (LLVMErrorRef e = LLVMOrcResourceTrackerRemove(rt)) LLVMConsumeError(e);
            LLVMOrcReleaseResourceTracker(rt);
        }
    }
};

struct JitFragment {
    const Plan* input{};   // what feeds the chain
    size_t width{};        // the input row's
    std::string name;
    int32_t (*fn)(Env*, const Value*){};
    std::shared_ptr<JitCode> code;
};

bool jit_available() noexcept { return the_jit().ok; }

namespace {

enum class Cat { none, boolean, integer, real };

Cat cat_of(TypeId t) noexcept
{
    switch (t) {
        case TypeId::boolean: return Cat::boolean;
        case TypeId::int2:
        case TypeId::int4:
        case TypeId::int8:
        case TypeId::ubigint: return Cat::integer;
        case TypeId::float8: return Cat::real;
        default: return Cat::none;
    }
}

bool chainable(const Plan& p) noexcept
{
    switch (p.kind) {
        case PK::filter:
        case PK::project:
        case PK::extend:
            return true;
        case PK::lookup:
            return p.rel != nullptr && p.mode != LookupMode::count
                && (p.view == LookupView::cur || p.view == LookupView::old);
        default:
            return false;
    }
}

// A value in the code: its null flag (i1) and its payload (i1, i64 or double).
struct CV {
    LLVMValueRef null;
    LLVMValueRef v;
};

// A row in the code: a Value array and its width.
struct RowV {
    LLVMValueRef buf;
    size_t n;
};

size_t off_null, off_i, value_size;

void init_offsets()
{
    Value v;
    const auto* base = reinterpret_cast<const char*>(&v);
    off_null = size_t(reinterpret_cast<const char*>(&v.null) - base);
    off_i = size_t(reinterpret_cast<const char*>(&v.i) - base);
    value_size = sizeof(Value);
}

class Gen {
public:
    Gen(LLVMContextRef c, LLVMModuleRef m): C(c), M(m)
    {
        B = LLVMCreateBuilderInContext(C);
        i1 = LLVMInt1TypeInContext(C);
        i8 = LLVMInt8TypeInContext(C);
        i32 = LLVMInt32TypeInContext(C);
        i64 = LLVMInt64TypeInContext(C);
        f64 = LLVMDoubleTypeInContext(C);
        ptr = LLVMPointerTypeInContext(C, 0);
        LLVMTypeRef fargs[] = {ptr, ptr};
        frag_ty = LLVMFunctionType(i32, fargs, 2, 0);
    }
    ~Gen() { LLVMDisposeBuilder(B); }

    // One fragment: `chain` from the top down.
    void fragment(const std::string& name, const std::vector<const Plan*>& chain, size_t in_width)
    {
        F = LLVMAddFunction(M, name.c_str(), frag_ty);
        entry = LLVMAppendBasicBlockInContext(C, F, "entry");
        LLVMBasicBlockRef start = LLVMAppendBasicBlockInContext(C, F, "start");
        stop_bb = LLVMAppendBasicBlockInContext(C, F, "stop");
        err_bb = LLVMAppendBasicBlockInContext(C, F, "err");
        LLVMBasicBlockRef done = LLVMAppendBasicBlockInContext(C, F, "done");
        LLVMPositionBuilderAtEnd(B, stop_bb);
        LLVMBuildRet(B, LLVMConstInt(i32, 0, 0));
        LLVMPositionBuilderAtEnd(B, err_bb);
        LLVMBuildRet(B, LLVMConstInt(i32, 2, 0));
        LLVMPositionBuilderAtEnd(B, done);
        LLVMBuildRet(B, LLVMConstInt(i32, 1, 0));

        env = LLVMGetParam(F, 0);
        ops.assign(chain.rbegin(), chain.rend());   // from the input up

        // The input row is copied when an operator appends to it.
        size_t width = in_width, max_width = in_width;
        bool appends = false;
        for (const Plan* op: ops) {
            if (op->kind == PK::project) break;
            if (op->kind == PK::extend || (op->kind == PK::lookup && op->mode == LookupMode::join)) {
                appends = true;
                width = op->types.size();
                max_width = std::max(max_width, width);
            }
        }
        LLVMPositionBuilderAtEnd(B, start);
        RowV row{LLVMGetParam(F, 1), in_width};
        if (appends) {
            LLVMValueRef buf = values(max_width, "row");
            if (in_width) {
                LLVMBuildMemCpy(B, buf, 16, row.buf, 16, LLVMConstInt(i64, in_width * value_size, 0));
            }
            row.buf = buf;
        }
        gen(0, row, done);
        LLVMPositionBuilderAtEnd(B, entry);
        LLVMBuildBr(B, start);
    }

private:
    LLVMContextRef C;
    LLVMModuleRef M;
    LLVMBuilderRef B;
    LLVMTypeRef i1, i8, i32, i64, f64, ptr, frag_ty;
    LLVMValueRef F{}, env{};
    LLVMBasicBlockRef entry{}, stop_bb{}, err_bb{};
    std::vector<const Plan*> ops;

    // ---- helpers

    LLVMBasicBlockRef block(const char* name) { return LLVMAppendBasicBlockInContext(C, F, name); }

    // An array of n Values in the entry block (out of every loop).
    LLVMValueRef values(size_t n, const char* name)
    {
        LLVMBasicBlockRef cur = LLVMGetInsertBlock(B);
        LLVMPositionBuilderAtEnd(B, entry);
        LLVMTypeRef ty = LLVMArrayType2(i8, std::max<size_t>(n, 1) * value_size);
        LLVMValueRef a = LLVMBuildAlloca(B, ty, name);
        LLVMSetAlignment(a, 16);
        LLVMPositionBuilderAtEnd(B, cur);
        return a;
    }

    LLVMValueRef bytes(size_t n, const char* name)
    {
        LLVMBasicBlockRef cur = LLVMGetInsertBlock(B);
        LLVMPositionBuilderAtEnd(B, entry);
        LLVMValueRef a = LLVMBuildAlloca(B, LLVMArrayType2(i8, n), name);
        LLVMSetAlignment(a, 16);
        LLVMPositionBuilderAtEnd(B, cur);
        return a;
    }

    LLVMValueRef at(LLVMValueRef base, size_t off)
    {
        if (!off) return base;
        LLVMValueRef idx = LLVMConstInt(i64, off, 0);
        return LLVMBuildGEP2(B, i8, base, &idx, 1, "");
    }

    LLVMValueRef slot(const RowV& r, size_t i) { return at(r.buf, i * value_size); }

    LLVMValueRef fnptr(void* f, LLVMTypeRef ty)
    {
        (void)ty;
        return LLVMConstIntToPtr(LLVMConstInt(i64, reinterpret_cast<uintptr_t>(f), 0), ptr);
    }

    LLVMValueRef cptr(const void* p) { return LLVMConstIntToPtr(LLVMConstInt(i64, reinterpret_cast<uintptr_t>(p), 0), ptr); }

    LLVMValueRef call(void* f, LLVMTypeRef ret, std::initializer_list<LLVMValueRef> args)
    {
        std::vector<LLVMTypeRef> ts;
        std::vector<LLVMValueRef> as(args);
        for (auto a: as) ts.push_back(LLVMTypeOf(a));
        LLVMTypeRef ty = LLVMFunctionType(ret, ts.data(), unsigned(ts.size()), 0);
        return LLVMBuildCall2(B, ty, fnptr(f, ty), as.data(), unsigned(as.size()), "");
    }

    LLVMTypeRef payload_ty(Cat c) { return c == Cat::boolean ? i1 : c == Cat::real ? f64 : i64; }

    CV load(LLVMValueRef v, Cat c)
    {
        LLVMValueRef nb = LLVMBuildLoad2(B, i8, at(v, off_null), "");
        CV r;
        r.null = LLVMBuildICmp(B, LLVMIntNE, nb, LLVMConstInt(i8, 0, 0), "");
        if (c == Cat::boolean) {
            LLVMValueRef b = LLVMBuildLoad2(B, i8, at(v, off_i), "");
            r.v = LLVMBuildICmp(B, LLVMIntNE, b, LLVMConstInt(i8, 0, 0), "");
        }
        else {
            r.v = LLVMBuildLoad2(B, payload_ty(c), at(v, off_i), "");
        }
        return r;
    }

    void store(LLVMValueRef v, TypeId t, const CV& x)
    {
        LLVMBuildStore(B, LLVMConstInt(i8, uint64_t(t), 0), v);
        LLVMBuildStore(B, LLVMBuildZExt(B, x.null, i8, ""), at(v, off_null));
        if (cat_of(t) == Cat::boolean) {
            LLVMBuildStore(B, LLVMBuildZExt(B, x.v, i8, ""), at(v, off_i));
        }
        else {
            LLVMBuildStore(B, x.v, at(v, off_i));
        }
    }

    LLVMValueRef zero(Cat c)
    {
        return c == Cat::real ? LLVMConstReal(f64, 0) : LLVMConstInt(payload_ty(c), 0, 0);
    }

    // rt_eval of e on the row into `out`; errors to err_bb.
    void slow(const BExpr& e, const RowV& row, LLVMValueRef out)
    {
        LLVMValueRef st = call((void*)&rt_eval, i32,
                               {env, cptr(&e), row.buf, LLVMConstInt(i64, row.n, 0), out});
        LLVMBasicBlockRef ok = block("eval_ok");
        LLVMBuildCondBr(B, LLVMBuildICmp(B, LLVMIntEQ, st, LLVMConstInt(i32, 2, 0), ""), err_bb, ok);
        LLVMPositionBuilderAtEnd(B, ok);
    }

    // ---- expressions

    bool native(const BExpr& e)
    {
        const Cat c = cat_of(e.type.id);
        if (c == Cat::none) return false;
        auto args_native = [&](Cat want) {
            for (const auto& a: e.args) {
                if (cat_of(a->type.id) != want || !native(*a)) return false;
            }
            return true;
        };
        switch (e.kind) {
            case BK::constant:
            case BK::column:
            case BK::param:
                return true;
            case BK::is_null:
                return cat_of(e.args[0]->type.id) != Cat::none && native(*e.args[0]);
            case BK::dl: {
                if (e.args.empty()) return false;
                const Cat a = cat_of(e.args[0]->type.id);
                if (!args_native(a)) return false;
                if (a == Cat::boolean) return false;
                const bool same_types = std::all_of(e.args.begin(), e.args.end(),
                                                    [&](const BExprP& x) { return x->type.id == e.args[0]->type.id; });
                if (!same_types) return false;
                switch (e.dl) {
                    case DlFn::eq: case DlFn::ne: case DlFn::add: case DlFn::sub: case DlFn::mul:
                    case DlFn::div: case DlFn::neg:
                        return true;
                    case DlFn::lt: case DlFn::le: case DlFn::gt: case DlFn::ge:
                    case DlFn::mod: case DlFn::band: case DlFn::bor: case DlFn::bxor: case DlFn::bshl: case DlFn::bshr:
                    case DlFn::bshru: case DlFn::bnot: case DlFn::land: case DlFn::lor: case DlFn::lxor: case DlFn::lnot:
                    case DlFn::min: case DlFn::max:
                        return a == Cat::integer;
                    default:
                        return false;
                }
            }
            case BK::call:
                switch (e.fn) {
                    case Fn::and_: case Fn::or_: case Fn::not_:
                        return args_native(Cat::boolean);
                    case Fn::eq: case Fn::ne: case Fn::lt: case Fn::le: case Fn::gt: case Fn::ge:
                        return e.args.size() == 2 && e.args[0]->type.id == e.args[1]->type.id
                            && cat_of(e.args[0]->type.id) == Cat::integer && args_native(Cat::integer);
                    case Fn::add: case Fn::sub: case Fn::mul:
                        return c == Cat::integer && e.type.id != TypeId::ubigint && e.args.size() == 2
                            && args_native(Cat::integer);
                    default:
                        return false;
                }
            default:
                return false;
        }
    }

    // The value of e (of a native category) on the row.
    CV expr(const BExpr& e, const RowV& row)
    {
        const Cat c = cat_of(e.type.id);
        if (!native(e)) {
            LLVMValueRef tmp = values(1, "tmp");
            slow(e, row, tmp);
            return load(tmp, c);
        }
        switch (e.kind) {
            case BK::constant: {
                CV r;
                r.null = LLVMConstInt(i1, e.val.null, 0);
                if (e.val.null) r.v = zero(c);
                else if (c == Cat::boolean) r.v = LLVMConstInt(i1, e.val.b, 0);
                else if (c == Cat::real) r.v = LLVMConstReal(f64, e.val.f);
                else r.v = LLVMConstInt(i64, uint64_t(e.val.i), 1);
                return r;
            }
            case BK::column:
                return load(slot(row, size_t(e.index)), c);
            case BK::param: {
                LLVMValueRef p = call((void*)&rt_param, ptr, {env, LLVMConstInt(i32, uint64_t(e.index), 0)});
                return load(p, c);
            }
            case BK::is_null: {
                CV a = expr(*e.args[0], row);
                LLVMValueRef v = e.negated ? LLVMBuildNot(B, a.null, "") : a.null;
                return {LLVMConstInt(i1, 0, 0), v};
            }
            case BK::dl: return dl(e, row);
            case BK::call:
                if (e.fn == Fn::and_ || e.fn == Fn::or_) return logic(e, row);
                if (e.fn == Fn::not_) {
                    CV a = expr(*e.args[0], row);
                    return {a.null, LLVMBuildNot(B, a.v, "")};
                }
                return sql_call(e, row);
            default:
                break;
        }
        return {LLVMConstInt(i1, 1, 0), zero(c)};
    }

    // Strict: every argument, left to right, then NULL if any is (the
    // interpreter's: an argument's error is raised past another's NULL).
    template <typename Op>
    CV strict(const BExpr& e, const RowV& row, Op&& op)
    {
        const Cat c = cat_of(e.type.id);
        LLVMBasicBlockRef null_bb = block("null");
        LLVMBasicBlockRef join = block("join");
        std::vector<LLVMValueRef> vals;
        LLVMValueRef any_null = LLVMConstInt(i1, 0, 0);
        for (const auto& a: e.args) {
            CV x = expr(*a, row);
            any_null = LLVMBuildOr(B, any_null, x.null, "");
            vals.push_back(x.v);
        }
        {
            LLVMBasicBlockRef next = block("args");
            LLVMBuildCondBr(B, any_null, null_bb, next);
            LLVMPositionBuilderAtEnd(B, next);
        }
        CV r = op(vals);
        LLVMBasicBlockRef from = LLVMGetInsertBlock(B);
        LLVMBuildBr(B, join);
        LLVMPositionBuilderAtEnd(B, null_bb);
        LLVMBuildBr(B, join);
        LLVMPositionBuilderAtEnd(B, join);
        LLVMValueRef pn = LLVMBuildPhi(B, i1, "");
        LLVMValueRef in_n[] = {r.null, LLVMConstInt(i1, 1, 0)};
        LLVMBasicBlockRef in_b[] = {from, null_bb};
        LLVMAddIncoming(pn, in_n, in_b, 2);
        LLVMValueRef pv = LLVMBuildPhi(B, payload_ty(c), "");
        LLVMValueRef in_v[] = {r.v, zero(c)};
        LLVMAddIncoming(pv, in_v, in_b, 2);
        return {pn, pv};
    }

    CV dl(const BExpr& e, const RowV& row)
    {
        const TypeId t = e.args[0]->type.id;
        const Cat a = cat_of(t);
        const bool uns = t == TypeId::ubigint;
        const LLVMValueRef no = LLVMConstInt(i1, 0, 0);
        return strict(e, row, [&](std::vector<LLVMValueRef>& v) -> CV {
            auto icmp = [&](LLVMIntPredicate sp, LLVMIntPredicate up) {
                return CV{no, LLVMBuildICmp(B, uns ? up : sp, v[0], v[1], "")};
            };
            auto bool_int = [&](LLVMValueRef b) { return LLVMBuildZExt(B, b, i64, ""); };
            auto nz = [&](LLVMValueRef x) { return LLVMBuildICmp(B, LLVMIntNE, x, LLVMConstInt(i64, 0, 0), ""); };
            switch (e.dl) {
                case DlFn::eq:
                    if (a == Cat::real) return CV{no, LLVMBuildFCmp(B, LLVMRealOEQ, v[0], v[1], "")};
                    return icmp(LLVMIntEQ, LLVMIntEQ);
                case DlFn::ne:
                    if (a == Cat::real) return CV{no, LLVMBuildFCmp(B, LLVMRealUNE, v[0], v[1], "")};
                    return icmp(LLVMIntNE, LLVMIntNE);
                case DlFn::lt: return icmp(LLVMIntSLT, LLVMIntULT);
                case DlFn::le: return icmp(LLVMIntSLE, LLVMIntULE);
                case DlFn::gt: return icmp(LLVMIntSGT, LLVMIntUGT);
                case DlFn::ge: return icmp(LLVMIntSGE, LLVMIntUGE);
                case DlFn::neg:
                    if (a == Cat::real) return CV{no, LLVMBuildFNeg(B, v[0], "")};
                    return CV{no, LLVMBuildSub(B, LLVMConstInt(i64, 0, 0), v[0], "")};
                case DlFn::bnot: return CV{no, LLVMBuildNot(B, v[0], "")};
                case DlFn::lnot: return CV{no, bool_int(LLVMBuildNot(B, nz(v[0]), ""))};
                default: break;
            }
            // Left to right.
            LLVMValueRef acc = v[0];
            LLVMValueRef fail = no;
            for (size_t i = 1; i < v.size(); i++) {
                LLVMValueRef w = v[i];
                if (a == Cat::real) {
                    switch (e.dl) {
                        case DlFn::add: acc = LLVMBuildFAdd(B, acc, w, ""); break;
                        case DlFn::sub: acc = LLVMBuildFSub(B, acc, w, ""); break;
                        case DlFn::mul: acc = LLVMBuildFMul(B, acc, w, ""); break;
                        default: acc = LLVMBuildFDiv(B, acc, w, ""); break;
                    }
                    continue;
                }
                switch (e.dl) {
                    case DlFn::add: acc = LLVMBuildAdd(B, acc, w, ""); break;
                    case DlFn::sub: acc = LLVMBuildSub(B, acc, w, ""); break;
                    case DlFn::mul: acc = LLVMBuildMul(B, acc, w, ""); break;
                    case DlFn::div:
                    case DlFn::mod: {
                        LLVMValueRef bad = LLVMBuildICmp(B, LLVMIntEQ, w, LLVMConstInt(i64, 0, 0), "");
                        if (!uns) {
                            LLVMValueRef mn = LLVMBuildICmp(B, LLVMIntEQ, acc, LLVMConstInt(i64, uint64_t(INT64_MIN), 1), "");
                            LLVMValueRef m1 = LLVMBuildICmp(B, LLVMIntEQ, w, LLVMConstInt(i64, uint64_t(-1), 1), "");
                            bad = LLVMBuildOr(B, bad, LLVMBuildAnd(B, mn, m1, ""), "");
                        }
                        fail = LLVMBuildOr(B, fail, bad, "");
                        LLVMValueRef d = LLVMBuildSelect(B, bad, LLVMConstInt(i64, 1, 0), w, "");
                        LLVMValueRef x = LLVMBuildSelect(B, bad, LLVMConstInt(i64, 0, 0), acc, "");
                        if (e.dl == DlFn::div) acc = uns ? LLVMBuildUDiv(B, x, d, "") : LLVMBuildSDiv(B, x, d, "");
                        else acc = uns ? LLVMBuildURem(B, x, d, "") : LLVMBuildSRem(B, x, d, "");
                        break;
                    }
                    case DlFn::band: acc = LLVMBuildAnd(B, acc, w, ""); break;
                    case DlFn::bor: acc = LLVMBuildOr(B, acc, w, ""); break;
                    case DlFn::bxor: acc = LLVMBuildXor(B, acc, w, ""); break;
                    case DlFn::bshl:
                    case DlFn::bshr:
                    case DlFn::bshru: {
                        LLVMValueRef sh = LLVMBuildAnd(B, w, LLVMConstInt(i64, 63, 0), "");
                        if (e.dl == DlFn::bshl) acc = LLVMBuildShl(B, acc, sh, "");
                        else if (e.dl == DlFn::bshru || uns) acc = LLVMBuildLShr(B, acc, sh, "");
                        else acc = LLVMBuildAShr(B, acc, sh, "");
                        break;
                    }
                    case DlFn::land: acc = bool_int(LLVMBuildAnd(B, nz(acc), nz(w), "")); break;
                    case DlFn::lor: acc = bool_int(LLVMBuildOr(B, nz(acc), nz(w), "")); break;
                    case DlFn::lxor: acc = bool_int(LLVMBuildXor(B, nz(acc), nz(w), "")); break;
                    case DlFn::min:
                    case DlFn::max: {
                        LLVMIntPredicate pr = e.dl == DlFn::min ? (uns ? LLVMIntULT : LLVMIntSLT) : (uns ? LLVMIntUGT : LLVMIntSGT);
                        acc = LLVMBuildSelect(B, LLVMBuildICmp(B, pr, w, acc, ""), w, acc, "");
                        break;
                    }
                    default: break;
                }
            }
            return CV{fail, acc};
        });
    }

    // SQL's AND and OR: three-valued, the right side only when the left
    // does not decide (it may fail).
    CV logic(const BExpr& e, const RowV& row)
    {
        const bool is_and = e.fn == Fn::and_;
        const LLVMValueRef decides = is_and ? LLVMConstInt(i1, 0, 0) : LLVMConstInt(i1, 1, 0);
        CV a = expr(*e.args[0], row);
        LLVMValueRef a_dec = LLVMBuildAnd(B, LLVMBuildNot(B, a.null, ""), LLVMBuildICmp(B, LLVMIntEQ, a.v, decides, ""), "");
        LLVMBasicBlockRef from_a = LLVMGetInsertBlock(B);
        LLVMBasicBlockRef rhs = block("rhs");
        LLVMBasicBlockRef join = block("logic");
        LLVMBuildCondBr(B, a_dec, join, rhs);
        LLVMPositionBuilderAtEnd(B, rhs);
        CV b = expr(*e.args[1], row);
        LLVMValueRef b_dec = LLVMBuildAnd(B, LLVMBuildNot(B, b.null, ""), LLVMBuildICmp(B, LLVMIntEQ, b.v, decides, ""), "");
        // Not decided by b: NULL if either is, else the other value.
        LLVMValueRef any_null = LLVMBuildOr(B, a.null, b.null, "");
        LLVMValueRef rn = LLVMBuildSelect(B, b_dec, LLVMConstInt(i1, 0, 0), any_null, "");
        LLVMValueRef rv = LLVMBuildSelect(B, b_dec, decides, LLVMBuildNot(B, decides, ""), "");
        LLVMBasicBlockRef from_b = LLVMGetInsertBlock(B);
        LLVMBuildBr(B, join);
        LLVMPositionBuilderAtEnd(B, join);
        LLVMValueRef pn = LLVMBuildPhi(B, i1, "");
        LLVMValueRef pv = LLVMBuildPhi(B, i1, "");
        LLVMValueRef n_in[] = {LLVMConstInt(i1, 0, 0), rn};
        LLVMValueRef v_in[] = {decides, rv};
        LLVMBasicBlockRef bb[] = {from_a, from_b};
        LLVMAddIncoming(pn, n_in, bb, 2);
        LLVMAddIncoming(pv, v_in, bb, 2);
        return {pn, pv};
    }

    // SQL's comparisons of integers and overflow-checked +, -, *.
    CV sql_call(const BExpr& e, const RowV& row)
    {
        const LLVMValueRef no = LLVMConstInt(i1, 0, 0);
        const TypeId t = e.type.id;
        return strict(e, row, [&](std::vector<LLVMValueRef>& v) -> CV {
            switch (e.fn) {
                case Fn::eq: return {no, LLVMBuildICmp(B, LLVMIntEQ, v[0], v[1], "")};
                case Fn::ne: return {no, LLVMBuildICmp(B, LLVMIntNE, v[0], v[1], "")};
                case Fn::lt: return {no, LLVMBuildICmp(B, LLVMIntSLT, v[0], v[1], "")};
                case Fn::le: return {no, LLVMBuildICmp(B, LLVMIntSLE, v[0], v[1], "")};
                case Fn::gt: return {no, LLVMBuildICmp(B, LLVMIntSGT, v[0], v[1], "")};
                case Fn::ge: return {no, LLVMBuildICmp(B, LLVMIntSGE, v[0], v[1], "")};
                default: break;
            }
            const char* name = e.fn == Fn::add ? "llvm.sadd.with.overflow" : e.fn == Fn::sub ? "llvm.ssub.with.overflow"
                                                                                       : "llvm.smul.with.overflow";
            const unsigned id = LLVMLookupIntrinsicID(name, std::strlen(name));
            LLVMTypeRef tys[] = {i64};
            LLVMValueRef fn = LLVMGetIntrinsicDeclaration(M, id, tys, 1);
            LLVMTypeRef fty = LLVMIntrinsicGetType(C, id, tys, 1);
            LLVMValueRef args[] = {v[0], v[1]};
            LLVMValueRef r = LLVMBuildCall2(B, fty, fn, args, 2, "");
            LLVMValueRef val = LLVMBuildExtractValue(B, r, 0, "");
            LLVMValueRef ovf = LLVMBuildExtractValue(B, r, 1, "");
            if (t != TypeId::int8) {
                const int64_t lo = t == TypeId::int2 ? INT16_MIN : INT32_MIN;
                const int64_t hi = t == TypeId::int2 ? INT16_MAX : INT32_MAX;
                ovf = LLVMBuildOr(B, ovf, LLVMBuildICmp(B, LLVMIntSLT, val, LLVMConstInt(i64, uint64_t(lo), 1), ""), "");
                ovf = LLVMBuildOr(B, ovf, LLVMBuildICmp(B, LLVMIntSGT, val, LLVMConstInt(i64, uint64_t(hi), 1), ""), "");
            }
            // An overflow: the interpreter's error.
            LLVMBasicBlockRef bad = block("overflow");
            LLVMBasicBlockRef ok = block("no_overflow");
            LLVMBuildCondBr(B, ovf, bad, ok);
            LLVMPositionBuilderAtEnd(B, bad);
            LLVMValueRef tmp = values(1, "ovf");
            slow(e, row, tmp);
            LLVMBuildBr(B, err_bb);   // rt_eval failed as the interpreter does
            LLVMPositionBuilderAtEnd(B, ok);
            return {no, val};
        });
    }

    // e's value into a Value slot: natively or by rt_eval.
    void to_slot(const BExpr& e, const RowV& row, LLVMValueRef out)
    {
        if (cat_of(e.type.id) != Cat::none && native(e)) {
            store(out, e.type.id, expr(e, row));
            return;
        }
        slow(e, row, out);
    }

    LLVMValueRef slot_null(LLVMValueRef s)
    {
        LLVMValueRef nb = LLVMBuildLoad2(B, i8, at(s, off_null), "");
        return LLVMBuildICmp(B, LLVMIntNE, nb, LLVMConstInt(i8, 0, 0), "");
    }

    // ---- operators: the code of ops[k..] on `row`, then a branch to `cont`.

    void gen(size_t k, RowV row, LLVMBasicBlockRef cont)
    {
        if (k == ops.size()) {
            LLVMValueRef st = call((void*)&rt_sink, i32, {env, row.buf, LLVMConstInt(i64, row.n, 0)});
            LLVMValueRef sw = LLVMBuildSwitch(B, st, err_bb, 2);
            LLVMAddCase(sw, LLVMConstInt(i32, 1, 0), cont);
            LLVMAddCase(sw, LLVMConstInt(i32, 0, 0), stop_bb);
            return;
        }
        const Plan& p = *ops[k];
        switch (p.kind) {
            case PK::filter: {
                CV c = expr(*p.pred, row);
                LLVMValueRef ok = LLVMBuildAnd(B, LLVMBuildNot(B, c.null, ""), c.v, "");
                LLVMBasicBlockRef body = block("pass");
                LLVMBuildCondBr(B, ok, body, cont);
                LLVMPositionBuilderAtEnd(B, body);
                gen(k + 1, row, cont);
                return;
            }
            case PK::extend: {
                const size_t w = p.in->types.size();
                for (size_t i = 0; i < p.exprs.size(); i++) {
                    LLVMValueRef s = slot(row, w + i);
                    to_slot(*p.exprs[i], RowV{row.buf, w + i}, s);
                    LLVMBasicBlockRef next = block("extended");
                    LLVMBuildCondBr(B, slot_null(s), cont, next);
                    LLVMPositionBuilderAtEnd(B, next);
                }
                gen(k + 1, RowV{row.buf, w + p.exprs.size()}, cont);
                return;
            }
            case PK::project: {
                LLVMValueRef out = values(p.exprs.size(), "proj");
                for (size_t i = 0; i < p.exprs.size(); i++) {
                    to_slot(*p.exprs[i], row, at(out, i * value_size));
                }
                // The next operators may append to the projected row.
                size_t width = p.exprs.size(), max_width = width;
                for (size_t j = k + 1; j < ops.size() && ops[j]->kind != PK::project; j++) {
                    max_width = std::max(max_width, ops[j]->types.size());
                }
                if (max_width > width) {
                    LLVMValueRef big = values(max_width, "proj_row");
                    LLVMBuildMemCpy(B, big, 16, out, 16, LLVMConstInt(i64, width * value_size, 0));
                    out = big;
                }
                gen(k + 1, RowV{out, width}, cont);
                return;
            }
            case PK::lookup: {
                const size_t w = p.in->types.size();
                LLVMValueRef key = values(p.exprs.size(), "key");
                for (size_t i = 0; i < p.exprs.size(); i++) {
                    LLVMValueRef s = at(key, i * value_size);
                    to_slot(*p.exprs[i], row, s);
                    LLVMBasicBlockRef next = block("keyed");
                    LLVMBuildCondBr(B, slot_null(s), cont, next);
                    LLVMPositionBuilderAtEnd(B, next);
                }
                if (p.mode != LookupMode::join) {
                    LLVMValueRef found = call((void*)&rt_probe_any, i32, {env, cptr(&p), key});
                    LLVMValueRef yes = LLVMBuildICmp(B, LLVMIntNE, found, LLVMConstInt(i32, 0, 0), "");
                    LLVMBasicBlockRef body = block("matched");
                    if (p.mode == LookupMode::semi) LLVMBuildCondBr(B, yes, body, cont);
                    else LLVMBuildCondBr(B, yes, cont, body);
                    LLVMPositionBuilderAtEnd(B, body);
                    gen(k + 1, RowV{row.buf, w}, cont);
                    return;
                }
                LLVMValueRef st = bytes(sizeof(Probe), "probe");
                call((void*)&rt_probe_open, i32, {env, cptr(&p), key, st});
                LLVMBasicBlockRef loop = block("probe");
                LLVMBasicBlockRef body = block("match");
                LLVMBuildBr(B, loop);
                LLVMPositionBuilderAtEnd(B, loop);
                LLVMValueRef r = call((void*)&rt_probe_next, i64, {st});
                LLVMBuildCondBr(B, LLVMBuildICmp(B, LLVMIntSLT, r, LLVMConstInt(i64, 0, 0), ""), cont, body);
                LLVMPositionBuilderAtEnd(B, body);
                const Rows* rows = &p.rel->rows();
                const RowLayout& lay = rows->layout();
                LLVMValueRef words = nullptr;
                for (size_t i = 0; i < p.take.size(); i++) {
                    const uint32_t c = p.take[i];
                    const TypeId t = lay.types[c].id;
                    if (cat_of(t) == Cat::none) {
                        call((void*)&rt_cell, LLVMVoidTypeInContext(C), {cptr(rows), r, LLVMConstInt(i32, c, 0), slot(row, w + i)});
                        continue;
                    }
                    // The cell from the row's words: its null bit, its slot.
                    if (!words) words = call((void*)&rt_words, ptr, {cptr(rows), r});
                    LLVMValueRef nw = LLVMBuildLoad2(B, i64, at(words, (c >> 6) * 8), "");
                    LLVMValueRef nb = LLVMBuildTrunc(B, LLVMBuildLShr(B, nw, LLVMConstInt(i64, c & 63, 0), ""), i1, "");
                    LLVMValueRef sv = LLVMBuildLoad2(B, i64, at(words, size_t(lay.slot[c]) * 8), "");
                    LLVMValueRef out = slot(row, w + i);
                    LLVMBuildStore(B, LLVMConstInt(i8, uint64_t(t), 0), out);
                    LLVMBuildStore(B, LLVMBuildZExt(B, nb, i8, ""), at(out, off_null));
                    if (cat_of(t) == Cat::boolean) {
                        LLVMValueRef b = LLVMBuildICmp(B, LLVMIntNE, sv, LLVMConstInt(i64, 0, 0), "");
                        LLVMBuildStore(B, LLVMBuildZExt(B, b, i8, ""), at(out, off_i));
                    }
                    else {
                        LLVMBuildStore(B, sv, at(out, off_i));   // the integer's or the double's bits
                    }
                }
                gen(k + 1, RowV{row.buf, w + p.take.size()}, loop);
                return;
            }
            default:
                LLVMBuildBr(B, cont);
                return;
        }
    }
};

// A fragment's size: its expressions' nodes. LLVM's passes over a function
// grow faster than its size (Q-R12: 20000 expressions took 245 s and 1 GB,
// the JIT's lock held), so a fragment past MaxJitNodes runs interpreted.
constexpr size_t MaxJitNodes = 1000;

size_t expr_nodes(const BExpr& e, size_t limit)
{
    size_t n = 1;
    for (const auto& a: e.args) {
        if (a) n += expr_nodes(*a, limit);
        if (n > limit) return n;
    }
    for (const auto& a: e.items) {
        if (a) n += expr_nodes(*a, limit);
        if (n > limit) return n;
    }
    return n;
}

size_t chain_nodes(const std::vector<const Plan*>& chain)
{
    size_t n = 0;
    for (const Plan* p: chain) {
        if (p->pred) n += expr_nodes(*p->pred, MaxJitNodes);
        for (const auto& e: p->exprs) {
            if (e) n += expr_nodes(*e, MaxJitNodes);
            if (n > MaxJitNodes) return n;
        }
        if (n > MaxJitNodes) return n;
    }
    return n;
}

// The fragments of a tree: their chains, top down.
void find_fragments(Plan& p, std::vector<std::pair<Plan*, std::vector<const Plan*>>>& out)
{
    if (p.jit) {
        // Compiled already: its input may not be.
        if (p.jit->input) find_fragments(const_cast<Plan&>(*p.jit->input), out);
        return;
    }
    if (chainable(p)) {
        std::vector<const Plan*> chain;
        Plan* q = &p;
        while (q && chainable(*q)) {
            chain.push_back(q);
            q = q->in.get();
        }
        out.emplace_back(&p, std::move(chain));
        if (q) find_fragments(*q, out);
        return;
    }
    if (p.in) find_fragments(*p.in, out);
    if (p.in2) find_fragments(*p.in2, out);
}

}

bool jit_compile(Plan& root)
{
    Plan* one[] = {&root};
    return jit_compile(std::span<Plan* const>(one));
}

bool jit_compile(std::span<Plan* const> roots)
{
    Jit& J = the_jit();
    if (!J.ok) return false;
    std::lock_guard lock(J.mutex);
    static const bool offsets = (init_offsets(), true);
    (void)offsets;

    std::vector<std::pair<Plan*, std::vector<const Plan*>>> frags;
    for (Plan* r: roots) find_fragments(*r, frags);
    std::erase_if(frags, [](const auto& f) { return chain_nodes(f.second) > MaxJitNodes; });
    if (frags.empty()) return false;

    LLVMContextRef C = LLVMOrcThreadSafeContextGetContext(J.tsc);
    const std::string mod_name = "memoria_sql_" + std::to_string(J.next_id++);
    LLVMModuleRef M = LLVMModuleCreateWithNameInContext(mod_name.c_str(), C);
    LLVMSetTarget(M, LLVMOrcLLJITGetTripleString(J.jit));
    LLVMSetDataLayout(M, LLVMOrcLLJITGetDataLayoutStr(J.jit));

    std::vector<std::shared_ptr<JitFragment>> made;
    {
        Gen g(C, M);
        for (size_t i = 0; i < frags.size(); i++) {
            auto f = std::make_shared<JitFragment>();
            f->name = mod_name + "_f" + std::to_string(i);
            const Plan* last = frags[i].second.back();
            f->input = last->in.get();
            f->width = f->input ? f->input->types.size() : 0;
            g.fragment(f->name, frags[i].second, f->width);
            made.push_back(std::move(f));
        }
    }
    char* msg = nullptr;
    if (LLVMVerifyModule(M, LLVMReturnStatusAction, &msg)) {
        std::fprintf(stderr, "memoria sql jit: invalid module: %s\n", msg);
        LLVMDisposeMessage(msg);
        LLVMDisposeModule(M);
        return false;
    }
    LLVMDisposeMessage(msg);
    LLVMPassBuilderOptionsRef po = LLVMCreatePassBuilderOptions();
    if (LLVMErrorRef e = LLVMRunPasses(M, (std::getenv("MEMORIA_SQL_JIT_OPT") ? std::getenv("MEMORIA_SQL_JIT_OPT") : "default<O1>"), J.tm, po)) LLVMConsumeError(e);
    LLVMDisposePassBuilderOptions(po);

    auto code = std::make_shared<JitCode>();
    code->rt = LLVMOrcJITDylibCreateResourceTracker(LLVMOrcLLJITGetMainJITDylib(J.jit));
    LLVMOrcThreadSafeModuleRef tsm = LLVMOrcCreateNewThreadSafeModule(M, J.tsc);
    if (LLVMErrorRef e = LLVMOrcLLJITAddLLVMIRModuleWithRT(J.jit, code->rt, tsm)) {
        LLVMConsumeError(e);
        return false;
    }
    for (size_t i = 0; i < made.size(); i++) {
        LLVMOrcExecutorAddress addr{};
        if (LLVMErrorRef e = LLVMOrcLLJITLookup(J.jit, &addr, made[i]->name.c_str())) {
            LLVMConsumeError(e);
            return false;
        }
        made[i]->fn = reinterpret_cast<int32_t (*)(Env*, const Value*)>(addr);
        made[i]->code = code;
    }
    for (size_t i = 0; i < made.size(); i++) {
        frags[i].first->jit = made[i];
    }
    return true;
}

Expected<bool> jit_run(const Plan& p, Ctx& ctx, const Sink& sink)
{
    const JitFragment& f = *p.jit;
    Env env{&ctx, &sink, {}};
    auto call = [&](const Value* row) -> Expected<bool> {
        const int32_t st = f.fn(&env, row);
        if (st == 2) {
            if (!env.err) return sql_error("XX000", "the JIT's code failed without an error");
            return Unexpected(std::move(*env.err));
        }
        return st == 1;
    };
    if (!f.input || f.input->kind == PK::one) {
        return call(nullptr);
    }
    return run(*f.input, ctx, [&](RowRef r) -> Expected<bool> { return call(r.data()); });
}

#endif

}
