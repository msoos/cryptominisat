// SharpSAT-TD is a modification of SharpSAT (MIT License, 2019 Marc Thurley).
//
// SharpSAT-TD -- Copyright (c) 2021 Tuukka Korhonen
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
// EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
// MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
// IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
// DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
// OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE
// OR OTHER DEALINGS IN THE SOFTWARE.

#pragma once

#include <array>
#include <iostream>
#include <vector>
#include <string>
#include <cassert>
#include <limits>
#include <algorithm>
#include <chrono>
#include <random>
/* #define DEBUG_ORACLE_VERB */

#ifdef DEBUG_ORACLE_VERB
#define oclv(x) do {cout << x << endl;} while(0)
#define oclv2(x) do {cout << x;} while(0)
#else
#define oclv(x) do {} while(0)
#define oclv2(x) do {} while(0)
#endif

#if defined(_WIN32)
    #define ORACLE_PUBLIC __declspec(dllexport)
#elif defined(__GNUC__) || defined(__clang__)
    #define ORACLE_PUBLIC __attribute__((visibility("default")))
#else
    #define ORACLE_PUBLIC
#endif

using std::array;

namespace sspp {
typedef int Lit;
typedef int Var;

using std::vector;
using std::string;

inline Lit Neg(Lit x) {
	return x^1;
}

inline Var VarOf(Lit x) {
	return x/2;
}

inline Lit PosLit(Var x) {
	return x*2;
}

inline Lit NegLit(Var x) {
	return x*2+1;
}

inline Lit MkLit(Var var, bool phase) {
	if (phase) {
		return PosLit(var);
	} else {
		return NegLit(var);
	}
}

inline bool IsPos(Lit x) {
	return !(x&1);
}

inline bool IsNeg(Lit x) {
	return x&1;
}

inline vector<Lit> Negate(vector<Lit> vec) {
	for (Lit& lit : vec) {
		lit = Neg(lit);
	}
	return vec;
}

template<typename T>
inline T RandInt(T a, T b, std::mt19937& gen) {
	return std::uniform_int_distribution<T>(a,b)(gen);
}

template<typename T>
void SwapDel(vector<T>& vec, size_t i) {
	assert(i < vec.size());
	std::swap(vec[i], vec.back());
	vec.pop_back();
}

namespace oracle {

struct TriState {
    TriState() = default;

    TriState(bool _b) {
        if (_b) val = 1;
        else val = 0;
    }

    static TriState unknown() {
        TriState tmp;
        tmp.val = 2;
        return tmp;
    }

    bool isTrue() const {return val == 1;}
    bool isFalse() const {return val == 0;}
    bool isUnknown() const {return val == 2;}
    int val;
};

inline std::ostream& operator<<(std::ostream& os, const TriState& ts) {
    if (ts.isTrue()) os << "true";
    else if (ts.isFalse()) os << "false";
    else if (ts.isUnknown()) os << "unknown";
    else assert(false);
    return os;
}

struct ORACLE_PUBLIC Stats {
    int64_t mems = 0;
    int64_t decisions = 0;
    int64_t propagations = 0;
    int64_t learned_clauses = 0;
    int64_t learned_bin_clauses = 0;
    int64_t learned_units = 0;
    int64_t learned_lits = 0;
    int64_t conflicts = 0;
    int64_t nontriv_redu = 0;
    int64_t forgot_clauses = 0;
    int64_t restarts = 0;
    int64_t cache_useful = 0;
    int64_t cache_added = 0;
    int64_t total_cache_lookups = 0;
    void Print() const;
};

struct Watch {
    // should align to 8+4+4=16 bytes
    size_t cls;
    Lit blit; // blocked literal
    int size;
};

struct VarC {
    size_t reason = 0;
    int level = 0;
    char phase = 0;
};

struct CInfo {
    size_t pt;
    int glue;
    int used;
    uint32_t total_used;
    bool Keep() const;
};


// Gets each clause that the oracle learns, and the IDs of the clauses that imply it, in the order of LRAT. Returns its ID
class ORACLE_PUBLIC ProofSink {
public:
    virtual ~ProofSink() = default;
    virtual int32_t learnt(const vector<Lit>& clause, const vector<int32_t>& chain) = 0;
};

class ORACLE_PUBLIC Oracle {
public:
    Oracle(int vars_, const vector<vector<Lit>>& clauses_);
    Oracle(int vars_, const vector<vector<Lit>>& clauses_, const vector<vector<Lit>>& learned_clauses_);

    void SetAssumpLit(Lit lit, bool freeze);
    void SetVerbosity(uint32_t _verb) { verb=_verb;}
    void SetRestartFactor(int f) { restart_factor = f; }
    void SetDbCleanInterval(uint32_t n) { db_clean_interval = n; }
    void SetTier1MaxGlue(int g) { tier1_max_glue = g; }
    void SetTier2MaxGlue(int g) { tier2_max_glue = g; }
    TriState Solve(const vector<Lit>& assumps, bool usecache=true, int64_t max_mems = 1000ULL*1000LL*1000LL);
    // Vivify all learned clauses: for each long learned clause, try to
    // remove literals by testing F ∧ NOT(clause \ {p}) for UNSAT. Must be
    // called at root level (CurLevel() == 1). Safe to call any time; if
    // the oracle is already UNSAT, this is a no-op. Returns the number of
    // lits removed across all vivified clauses.
    int Vivify(int64_t max_mems = 200LL*1000LL*1000LL);
    bool FreezeUnit(Lit unit);
    // id: of the clause, with a proof
    bool AddClauseIfNeededAndStr(vector<Lit> clause, bool entailed, int32_t id = 0);
    void AddClause(const vector<Lit>& clause, bool entailed);
    // Before any clause. Then clauses are only added with their ID, before the first Solve()
    void SetProof(ProofSink* sink) { proof = sink; unit_ids.resize(vars+1, 0); }
    void AddClauseWithID(const vector<Lit>& clause, int32_t id);
    // With a proof, after Solve() was false: the clauses that show it, together with the assumptions
    const vector<int32_t>& GetChain() const { return chain; }
    int32_t GetUnitID(Var v) const { return unit_ids[v]; }
    void PrintStats() const;
    vector<vector<Lit>> GetLearnedClauses(vector<int32_t>* ids = nullptr) const;
    vector<Lit> GetLearnedUnits(int max_var) const;

    int CurLevel() const;
    int LitVal(Lit lit) const;
    // Get the phase (polarity) of a variable from the last solution.
    // Returns 1 for true, 0 for false. Only valid after a SAT Solve().
    int GetPhase(Var v) const {
        if (cached_sol >= 0) return CachedSolPhase(cached_sol, v);
        return vs[v].phase;
    }
    const Stats& getStats() const {return stats;}
    void reset_mems() {stats.mems = 0;}

 public:
    // When true, take the slower but defensively-correct code paths added
    // post-f6b0a2d1 (freeze does Assign+Propagate+watch-cleanup+sol-cache
    // prune; LitReduntant skips non-false antecedents; FreezeUnit prunes
    // sol_cache). These fire rarely in typical workloads but are required
    // for correctness under certain backbone/batched-decision patterns.
    // Off by default — oracle_main / fuzzers flip it on; oracle_use keeps
    // the pre-f6b0a2d1 fast path.
    void SetStrictMode(bool s) { strict_mode = s; }

 private:
    ProofSink* proof = nullptr;
    vector<int32_t> clause_ids; // by clause start
    vector<int32_t> unit_ids; // by variable
    vector<int32_t> chain;
    vector<char> chain_done; // these two for MakeChain
    vector<int32_t> chain_units;
    void MakeChain(size_t conflict_clause, const vector<Lit>& clause);
    void LearnTopUnit(Lit unit, size_t reason_clause);
    int32_t empty_id = 0;
    void LearnEmpty(size_t conflict_clause);

    bool strict_mode = false;
    uint32_t verb = 0;
    uint32_t db_clean_interval = 10000;
    int tier1_max_glue = 2;
    int tier2_max_glue = 6;
    size_t total_confls = 0;
    size_t last_db_clean = 0;

    void AddOrigClause(vector<Lit> clause, bool entailed, int32_t id = 0);
    vector<Lit> clauses;
    vector<int> clause_pos; // watch replacement search start position (per clause start)
    vector<vector<Watch>> watches;
    vector<signed char> lit_val;
    vector<VarC> vs;

    bool unsat = false;
    int64_t cached_sol = -1; // index of the cached model SatByCache matched

    const int vars;
    size_t orig_clauses_size = 0;
    Stats stats;
    vector<Lit> prop_q;
    vector<Var> decided;
    vector<char> in_cc;

    std::mt19937 rand_gen;

    int64_t redu_it = 1;
    vector<char> seen;
    vector<int64_t> redu_seen;
    vector<Lit> redu_s;

    // Poison/removable marks for conflict minimization memoization
    // 0=unmarked, 1=removable, 2=poison
    vector<char> minimize_mark;
    vector<Var> minimize_marked_vars; // track which vars to clear
    vector<Var> redu_visited; // scratch space for LitReduntant (avoid heap allocs)

    int64_t lvl_it = 1;
    vector<int64_t> lvl_seen; // for computing LBD

    vector<Lit> learned_units;

    int restart_factor = 0;
    vector<int> luby;
    void InitLuby();
    int NextLuby();

    size_t num_lbd2_red_cls = 0;
    size_t num_used_red_cls = 0;
    void ResizeClauseDb();
    void BumpClause(size_t cls);
    vector<CInfo> cla_info;

    double var_inc = 1;
    double var_fact = 0;
    size_t heap_N;
    vector<double> var_act_heap;
    void BumpVar(Var v);
    void ActivateActivity(Var v);
    Var PopVarHeap();

    bool LitSat(Lit lit) const;
    bool LitAssigned(Lit lit) const;
    void Assign(Lit dec, size_t reason_clause, int level);
    void Decide(Lit dec, int level);
    void UnDecide(int level);

    TriState HardSolve(int64_t max_mems = 1000LL*1000LL*1000LL, int64_t mems_startup = 0);
    // True if conflict
    size_t Propagate(int level);

    size_t AddLearnedClause(const vector<Lit>& clause);
    bool LitReduntant(Lit lit);
    void PopLit(vector<Lit>& clause, int& confl_levels, int& impl_lits, int level);
    vector<Lit> LearnUip(size_t conflict_clause);
    int CDCLBT(size_t confl_clause, int min_level=0);

    // Found models, 64 per block: bit i of sol_cache[b*(vars+1) + v] is v's value in model 64*b+i
    vector<uint64_t> sol_cache;
    size_t sol_cache_num = 0;
    int CachedSolPhase(size_t i, Var v) const { return (sol_cache[(i/64)*(vars+1) + v] >> (i%64)) & 1; }
    void KeepCachedSols(const vector<size_t>& keep);
    void AddSolToCache();
    bool SatByCache(const vector<Lit>& assumps);
    void ClearSolCache();
    // Drop cached solutions that contradict a newly-frozen literal.
    // Must be called whenever a var becomes permanently assigned at level 1
    // after the cache has accumulated entries, otherwise SatByCache may
    // return a stale solution that violates the freeze.
    void PruneSolCacheForVar(Var v, uint8_t phase);
    void PruneSolCacheForVars(const std::pair<Var, uint8_t>* vps, size_t n);
};


inline int Oracle::LitVal(Lit lit) const {
    return lit_val[lit];
}

inline bool Oracle::LitSat(Lit lit) const {
    return LitVal(lit) > 0;
}

inline bool Oracle::LitAssigned(Lit lit) const {
    return LitVal(lit) != 0;
}

// TOP level is 1.
inline int Oracle::CurLevel() const {
    if (decided.empty()) {
        return 1;
    }
    return vs[decided.back()].level;
}

inline void Oracle::Decide(Lit dec, int level) {
    assert(LitVal(dec) == 0);
    stats.decisions++;
    Assign(dec, 0, level);
}

inline void Oracle::AddClause(const vector<Lit>& clause, bool entailed) {
    AddOrigClause(clause, entailed);
}

inline void Oracle::PrintStats() const {
    stats.Print();
}

inline bool CInfo::Keep() const {
    return glue <= 2;
}

} // namespace oracle
} // namespace sspp
