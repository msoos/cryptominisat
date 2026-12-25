/******************************************
Copyright (C) 2009-2020 Authors of CryptoMiniSat, see AUTHORS file

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.
***********************************************/

#include "ccnr_oracle_pre.h"
#include "constants.h"
#include "frat.h"
#include "solver.h"
#include "oracle/oracle.h"
#include "solvertypes.h"
#include "subsumeimplicit.h"
#include "distillerlongwithimpl.h"
#include "occsimplifier.h"
#include "time_mem.h"
#include "varreplacer.h"
#include "distillerbin.h"
#include <atomic>
#include <fstream>
#include <iomanip>

using namespace CMSat;

namespace CMSat {
    struct VarPair {
        uint32_t v1;
        uint32_t v2;
        uint32_t score;
    };
}

inline vector<int> negate(vector<int> vec) {
	for (int& lit : vec) lit = sspp::Neg(lit);
	return vec;
}

template<typename T>
void swapdel(vector<T>& vec, size_t i) {
	assert(i < vec.size());
	std::swap(vec[i], vec.back());
	vec.pop_back();
}

inline int orclit(const Lit x) {
    return (x.sign() ? ((x.var()+1)*2+1) : (x.var()+1)*2);
}

inline Lit orc_to_lit(int x) {
    uint32_t var = x/2-1;
    bool neg = x&1;
    return Lit(var, neg);
}

vector<vector<int>> Solver::get_irred_cls_for_oracle(vector<int32_t>* ids) const {
    vector<vector<int>> clauses;
    vector<int> tmp;
    for (const auto& off: long_irred_cls) {
        const Clause& cl = *cl_alloc.ptr(off);
        tmp.clear();
        for (auto const& l: cl) tmp.push_back(orclit(l));
        clauses.push_back(tmp);
        if (ids) ids->push_back(cl.stats.id);
    }
    for (uint32_t i = 0; i < nVars()*2; i++) {
        Lit l = Lit::toLit(i);
        for(auto const& ws: watches[l]) {
            if (!ws.is_bin() || ws.red())  continue;
            if (l < ws.lit2()) {
                tmp.clear();
                tmp.push_back(orclit(l));
                tmp.push_back(orclit(ws.lit2()));
                clauses.push_back(tmp);
                if (ids) ids->push_back(ws.get_id());
            }
        }
    }
    return clauses;
}

// Variable pairs that occur together in a clause -- the only pairs that can
// possibly have a binary clause between them
static vector<VarPair> get_cand_var_pairs(const vector<vector<int>>& clauses, const uint32_t nvars) {
    vector<vector<uint32_t>> pg(nvars);
    for (uint32_t v = 0; v < nvars; v++) pg[v].resize(nvars, 0);
    for (const auto& cl : clauses) {
        for (const auto& l1 : cl) { for (const auto& l2 : cl) {
            const uint32_t v1 = orc_to_lit(l1).var();
            const uint32_t v2 = orc_to_lit(l2).var();
            if (v1 < v2) pg[v1][v2]++;
        } }
    }

    vector<VarPair> varp;
    for (uint32_t v1 = 0; v1 < nvars; v1++) {
        for (uint32_t v2 = v1+1; v2 < nvars; v2++) {
            if (pg[v1][v2] > 0) varp.push_back({v1, v2, pg[v1][v2]});
        }
    }

    // Actually seems to slow it down. Strange. TODO
    /* std::sort(varp.begin(), varp.end(), [](const VarPair& a, const VarPair& b) { */
    /*         if (a.score == b.score) { */
    /*             if (a.v1 == b.v1) return a.v2 < b.v2; */
    /*             return a.v1 < b.v1; */
    /*         } */
    /*         return a.score > b.score;}); */
    return varp;
}

namespace {
// What the oracle learns, without the indicator variables
class LemmaLog : public sspp::oracle::ProofSink {
public:
    LemmaLog(Frat& _frat, int32_t& _clause_id, const uint32_t _nvars) : frat(_frat), clause_id(_clause_id), nvars(_nvars) {}
    int32_t learnt(const vector<sspp::Lit>& clause, const vector<int32_t>& chain) override {
        lits.clear();
        for (const auto& l: clause) if (orc_to_lit(l).var() < nvars) lits.push_back(orc_to_lit(l));
        frat << add << lemmacl << ++clause_id << lits << fratchain << chain << fin;
        return clause_id;
    }

private:
    Frat& frat;
    int32_t& clause_id;
    const uint32_t nvars;
    vector<Lit> lits;
};
}

// Vivifies (i.e. shortens) `clauses` in-place with the oracle.
// l_False: UNSAT was derived, l_Undef: ran out of mems, l_True: all clauses done
// proof, ids: if there is a proof, ids are those of the clauses
lbool Solver::oracle_vivif_cls(sspp::oracle::Oracle& oracle, vector<vector<int>>& clauses,
        const bool backbone_found, const int64_t tot_mems, const int64_t mems_per_call,
        uint64_t& lits_rem, sspp::oracle::ProofSink* proof, vector<int32_t>& ids) {
    for (uint32_t i = 0; i < clauses.size(); i++) {
        // Backbone has been found, this will never be shorter
        if (backbone_found && clauses[i].size() == 2) continue;

        for (int j = 0; j < (int)clauses[i].size(); j++) {
            if (oracle.getStats().mems > tot_mems) return l_Undef;
            auto assump = negate(clauses[i]);
            swapdel(assump, j);
            const auto ret = oracle.Solve(assump, true, mems_per_call);
            if (ret.isUnknown()) return l_Undef;
            if (ret.isFalse()) {
                sort(assump.begin(), assump.end());
                auto clause = negate(assump);
                if (proof) ids[i] = proof->learnt(clause, oracle.GetChain());
                oracle.AddClauseIfNeededAndStr(clause, true, proof ? ids[i] : 0);
                lits_rem += clauses[i].size()-clause.size();
                clauses[i] = clause;
                if (clause.empty()) {
                    *frat << add << ++clause_id << fratchain;
                    if (proof) *frat << ids[i];
                    *frat << fin;
                    set_unsat_cl_id(clause_id);
                    ok = false;
                    return l_False;
                }
                j = -1; //start from beginning
            }
        }
    }
    return l_True;
}

// Finds binary clauses -- and hence equivalent literals -- between variable pairs.
// l_False: UNSAT was derived, l_Undef: ran out of mems, l_True: all pairs done
lbool Solver::oracle_find_bins(sspp::oracle::Oracle& oracle, const vector<vector<int>>& clauses,
        const int64_t tot_mems, uint32_t& bin_added, uint32_t& equiv_added, sspp::oracle::ProofSink* proof) {
    const double pg_start_time = cpu_time();
    const auto varp = get_cand_var_pairs(clauses, nVars());
    verb_print(1, "[oracle-bin] potential pairs: " << varp.size()
            << " T: " << (cpu_time()-pg_start_time));
    const auto mems_per_call = conf.global_timeout_multiplier*433LL*1000LL * conf.oracle_mult;

    // Adds (a V b) if the oracle proves it. l_Undef means out of mems or UNSAT, check okay()
    auto add_bin_if_implied = [&](const Lit a, const Lit b) -> lbool {
        const auto ret = oracle.Solve({orclit(~a), orclit(~b)}, true, mems_per_call);
        if (ret.isUnknown()) return l_Undef;
        if (ret.isTrue()) return l_False;
        vector<int32_t> id;
        if (proof) id = {proof->learnt({orclit(a), orclit(b)}, oracle.GetChain())};
        Clause* cl = add_clause_int({a, b}, true, nullptr, true, nullptr, true, lit_Undef, false, false, &id);
        assert(!cl);
        if (!okay()) return l_Undef;
        bin_added++;
        oracle.AddClauseIfNeededAndStr({orclit(a), orclit(b)}, true, proof ? id[0] : 0);
        return l_True;
    };

    for (const auto& vp: varp) {
        if (var_data[vp.v1].removed != Removed::none) continue;
        if (var_data[vp.v2].removed != Removed::none) continue;
        if (value(vp.v1) != l_Undef) continue;
        if (value(vp.v2) != l_Undef) continue;
        if (oracle.getStats().mems > tot_mems) return l_Undef;

        const Lit l1 = Lit(vp.v1, false);
        const Lit l2 = Lit(vp.v2, false);

        // v1 == -v2, i.e. both (-v1 V -v2) and (v1 V v2) hold
        lbool ret = add_bin_if_implied(~l1, ~l2);
        if (ret == l_Undef) return okay() ? l_Undef : l_False;
        if (ret == l_True) {
            ret = add_bin_if_implied(l1, l2);
            if (ret == l_Undef) return okay() ? l_Undef : l_False;
            if (ret == l_True) { equiv_added++; continue; }
        }

        // v1 == v2, i.e. both (v1 V -v2) and (-v1 V v2) hold
        ret = add_bin_if_implied(l1, ~l2);
        if (ret == l_Undef) return okay() ? l_Undef : l_False;
        if (ret == l_False) continue;
        ret = add_bin_if_implied(~l1, l2);
        if (ret == l_Undef) return okay() ? l_Undef : l_False;
        if (ret == l_True) equiv_added++;
    }
    return l_True;
}

void Solver::dump_for_oracle(const char* token) const {
    static std::atomic<uint32_t> num_dumps{0};
    const string fname = conf.oracle_dump + "-" + std::to_string(num_dumps++) + "-" + token + ".cnf";
    std::ofstream f(fname);
    if (!f) throw std::runtime_error("cannot open oracle dump file " + fname);

    vector<Lit> units;
    for (uint32_t v = 0; v < nVars(); v++) if (value(v) != l_Undef) units.push_back(Lit(v, value(v) == l_False));
    const auto irred_cls = get_irred_cls_for_oracle();
    f << std::setprecision(17)
      << "c oracle-dump token: " << token << "\n"
      << "c replay: cryptominisat5 --verb 1 --oraclerun " << token
      << " --mult " << conf.global_timeout_multiplier
      << " --oraclemult " << conf.oracle_mult
      << " --oraclefindbins " << conf.oracle_find_bins
      << " --oraclegetlearnts " << conf.oracle_get_learnts
      << " --oracleremovedislearnt " << conf.oracle_removed_is_learnt
      << " --seed " << conf.orig_seed << " " << fname << "\n"
      << "p cnf " << nVars() << " " << units.size() + irred_cls.size() << "\n";
    for (const auto& l: units) f << l << " 0\n";
    for (const auto& cl: irred_cls) {
        for (const auto& l: cl) f << orc_to_lit(l) << " ";
        f << "0\n";
    }
    verb_print(1, "[oracle-dump] wrote " << fname);
}

bool Solver::oracle_vivif(int fast, bool& backbone_found) {
    assert(!frat->enabled() || frat->del_reasons_enabled());
    assert(okay());
    if (!bnns.empty()) return okay(); //Oracle is only given the clauses
    execute_inprocess_strategy(false, "must-renumber");
    if (!okay()) return okay();
    if (nVars() < 10) return okay();
    if (!conf.oracle_dump.empty()) {
        const char* token = nullptr;
        if (fast == 0) token = backbone_found ? "oracle-vivif-skipbins" : "oracle-vivif";
        else if (fast == 1 && backbone_found) token = "oracle-vivif-fast";
        else if (fast == 2 && !backbone_found) token = "oracle-vivif-veryfast";
        release_assert(token && "no schedule token replays this oracle_vivif() call");
        dump_for_oracle(token);
    }
    SimpStatsScope simp_stats_scope(this, "oracle-vivif");
    const double start_time = cpu_time();

    vector<int32_t> ids; //only with a proof
    auto clauses = get_irred_cls_for_oracle(frat->enabled() ? &ids : nullptr);
    if (frat->enabled()) {
        auto same_order = mtrand;
        std::shuffle(ids.begin(), ids.end(), same_order);
    }
    std::shuffle(clauses.begin(), clauses.end(), mtrand);
    for(auto& cl: clauses) std::shuffle(cl.begin(), cl.end(), mtrand);
    detach_and_free_all_irred_cls();

    static const vector<vector<int>> no_clauses;
    sspp::oracle::Oracle oracle(nVars(), frat->enabled() ? no_clauses : clauses); //with a proof they need their IDs
    LemmaLog lemmas(*frat, clause_id, nVars());
    LemmaLog* const proof = frat->enabled() ? &lemmas : nullptr;
    if (proof) {
        oracle.SetProof(proof);
        for (size_t i = 0; i < clauses.size(); i++) oracle.AddClauseWithID(clauses[i], ids[i]);
    }
    auto short_ids = ids; // of what is left of the clauses
    /* oracle.SetStrictMode(true); */
    oracle.SetVerbosity(2);
    const double build_time = cpu_time() - start_time;

    const double start_vivif_time = cpu_time();
    int64_t tot_vivif_mems = conf.global_timeout_multiplier*633LL*1000LL*1000LL * conf.oracle_mult;
    int64_t mems_per_call = conf.global_timeout_multiplier*200LL*1000LL*1000LL * conf.oracle_mult;
    if (fast > 0) { tot_vivif_mems /= (3*fast); mems_per_call /= (3*fast); }
    uint64_t lits_rem = 0;
    const lbool vivif_ret = oracle_vivif_cls(oracle, clauses, backbone_found,
            tot_vivif_mems, mems_per_call, lits_rem, proof, short_ids);
    if (vivif_ret == l_False) return false;
    const bool early_aborted_vivif = vivif_ret == l_Undef;
    if (!early_aborted_vivif) backbone_found = true;
    const auto oracle_vivif_mems_used = oracle.getStats().mems;
    const double vivif_time = cpu_time() - start_vivif_time;

    const auto tot_bin_mems = (int64_t)conf.oracle_find_bins*conf.global_timeout_multiplier*9LL*1000LL*1000LL * conf.oracle_mult;
    oracle.reset_mems();
    const double start_bin_time = cpu_time();
    uint32_t bin_added = 0;
    uint32_t equiv_added = 0;
    bool early_aborted_bin = false;
    if (conf.oracle_find_bins && nVars() < 10ULL*1000ULL) {
        const lbool bin_ret = oracle_find_bins(oracle, clauses, tot_bin_mems, bin_added, equiv_added, proof);
        if (bin_ret == l_False) return false;
        early_aborted_bin = bin_ret == l_Undef;
    }
    const double bin_time = cpu_time() - start_bin_time;
    const auto oracle_bin_mems_used = oracle.getStats().mems;

    const double start_finish_time = cpu_time();
    vector<Lit> tmp2;
    vector<int32_t> hint;
    auto add_with_hint = [&](const bool red = false, const ClauseStats* s = nullptr) {
        return add_clause_int(tmp2, red, s, true, nullptr, true, lit_Undef, false, false, &hint);
    };
    for(size_t i = 0; i < clauses.size(); i++) {
        tmp2.clear();
        for(const auto& l: clauses[i]) tmp2.push_back(orc_to_lit(l));
        const int32_t new_id = clause_id + 1;
        if (proof) hint = {short_ids[i]};
        const auto sat = proof ? std::find_if(tmp2.begin(), tmp2.end(), [&](const Lit l) { return value(l) == l_True; }) : tmp2.end();
        const int32_t reason = sat == tmp2.end() ? new_id : unit_cl_IDs[sat->var()];
        Clause* cl2 = add_with_hint();
        if (proof) {
            assert((clause_id >= new_id) == (sat == tmp2.end()));
            *frat << del << ids[i] << tmp2 << fratchain << reason << fin;
        }
        if (cl2) long_irred_cls.push_back(cl_alloc.get_offset(cl2));
        if (!okay()) return false;
    }

    vector<int32_t> learnt_ids;
    const auto learnt = oracle.GetLearnedClauses(proof ? &learnt_ids : nullptr);
    for (size_t i = 0; i < learnt.size(); i++) {
        const auto& cl = learnt[i];
        if (proof) hint = {learnt_ids[i]};
        tmp2.clear();
        for(const auto& l: cl) tmp2.push_back(orc_to_lit(l));
        if (cl.size() == 1) {
            Clause* cl2 = add_with_hint();
            assert(!cl2);
            if (!okay()) return false;
        } else if (conf.oracle_get_learnts) {
            ClauseStats s;
            s.which_red_array = 0;
            s.id = ++clause_id;
            s.glue = cl.size();
            Clause* cl2 = add_with_hint(true, &s);
            if (cl2) long_red_cls[0].push_back(cl_alloc.get_offset(cl2));
            if (!okay()) return false;
        }
    }
    execute_inprocess_strategy(false, "must-scc-vrepl");
    if (!okay()) return okay();
    const double finish_time = cpu_time() - start_finish_time;

    // The T-s below are disjoint: build+vivif+bin+finish == total
    verb_print(1, "[oracle-vivif]"
            << " lits-rem: " << lits_rem
            << " learnt-units: " << oracle.getStats().learned_units
            << " T-out: " << (early_aborted_vivif ? "Y" : "N")
            << " T-remain: " << stats_line_percent(tot_vivif_mems-oracle_vivif_mems_used, tot_vivif_mems) << "%"
            << " buildT: " << std::setprecision(2) << build_time
            << " T: " << std::setprecision(2) << vivif_time);

    verb_print(1, "[oracle-bin]"
            << " bin-added: " << bin_added
            << " equiv-added: " << equiv_added
            << " T-out: " << (early_aborted_bin ? "Y" : "N")
            << " T-remain: " << stats_line_percent(tot_bin_mems-oracle_bin_mems_used, tot_bin_mems) << "%"
            << " T: " << std::setprecision(2) << bin_time);

    verb_print(1, "[oracle-vivif] oracle"
        << " decisions: " << print_value_kilo_mega(oracle.getStats().decisions)
        << " props: " << print_value_kilo_mega(oracle.getStats().propagations)
        << " conflicts: " << print_value_kilo_mega(oracle.getStats().conflicts)
        << " restarts: " << print_value_kilo_mega(oracle.getStats().restarts)
        << " cache lookups: " << print_value_kilo_mega(oracle.getStats().total_cache_lookups));
    verb_print(1, "[oracle-vivif] cache usefulness: "
            << std::setprecision(0) << std::fixed <<
            safe_div(oracle.getStats().cache_useful, oracle.getStats().total_cache_lookups)*100.0 << "%"
            << std::setprecision(2)
            << " finishT: " << finish_time
            << " total T: " << (cpu_time() - start_time));
    return okay();
}

void Solver::dump_cls_oracle(const string fname, const vector<OracleDat>& cs)
{
    vector<sspp::Lit> tmp;
    std::ofstream fout(fname.c_str());
    fout << nVars() << endl;
    for(const auto & c : cs) {
         tmp.clear();
        if (!c.binary) {
            Clause& cl = *cl_alloc.ptr(c.off);
            for(auto const& l: cl) assert(l.var() < nVars());
            for(auto const& l: cl) tmp.push_back(orclit(l));
        } else {
            const OracleBin& b = c.bin;
            assert(b.l1.var() < nVars());
            assert(b.l2.var() < nVars());
            tmp.push_back(orclit(b.l1));
            tmp.push_back(orclit(b.l2));
        }
        for(auto const& l: tmp) fout << l << " ";
        fout << endl;
    }
}

void Solver::print_cs_ordering(const vector<OracleDat>& cs) const
{
    for(const auto& c: cs) {
        cout << "c.bin:" << c.binary;
        if (!c.binary) cout << " offs: " << c.off;
        else {
            cout << " bincl: " << c.bin.l1 << "," << c.bin.l2;
        }

        cout << " c.val: ";
        for(const auto& v: c.val) cout << v << " ";
        cout << endl;
    }
}

vector<vector<uint16_t>> Solver::compute_edge_weights() const
{
    vector<vector<uint16_t>> edgew(nVars());
    for (uint32_t i = 0; i < nVars(); i++) edgew[i].resize(nVars(), 0);
    for (const auto& off: long_irred_cls) {
        Clause& cl = *cl_alloc.ptr(off);
        for (auto const& l1 : cl) { for (auto const& l2 : cl) {
            uint32_t v1 = l1.var();
            uint32_t v2 = l2.var();
            if (v1 < v2 && edgew[v1][v2] != UINT16_MAX) edgew[v1][v2]++;
        } }
    }
    for (uint32_t i = 0; i < nVars()*2; i++) {
        Lit l = Lit::toLit(i);
        for(auto const& ws: watches[l]) {
            if (!ws.is_bin() || ws.red())  continue;
            uint32_t v1 = l.var();
            uint32_t v2 = ws.lit2().var();
            if (v1 < v2 && edgew[v1][v2] != UINT16_MAX) edgew[v1][v2]++;
        }
    }
    return edgew;
}

vector<Solver::OracleDat> Solver::order_clauses_for_oracle() const
{
    vector<vector<uint16_t>> edgew;
    bool edgew_avail = false;
    // Cutoff to limit memory usage. Otherwise it's n**2 memory usage
    if (nVars() < 35000) { edgew = compute_edge_weights(); edgew_avail = true; }
    vector<OracleDat> cs;
    array<int, ORACLE_DAT_SIZE> ww;
    for (const auto& off: long_irred_cls) {
        Clause& cl = *cl_alloc.ptr(off);
        assert(!cl.red());
        ww = {};
        if (edgew_avail) {
            for (auto const& l1 : cl) { for (auto const& l2: cl) {
                const uint32_t v1 = l1.var();
                const uint32_t v2 = l2.var();
                if (v1 < v2) {
                    assert(edgew[v1][v2] >= 1);
                    if (edgew[v1][v2] <= ww.size()) ww[edgew[v1][v2]-1]--;
                }
            } }
        } else ww[0] = cl.size();
        cs.emplace_back(ww, off);
    }

    for (uint32_t i = 0; i < nVars()*2; i++) {
        Lit l = Lit::toLit(i);
        for(auto const& ws: watches[l]) {
            if (!ws.is_bin() || ws.red())  continue;
            const uint32_t v1 = l.var();
            const uint32_t v2 = ws.lit2().var();
            if (v1 < v2) {
                ww = {};
                if (edgew_avail) {
                    assert(edgew[v1][v2] >= 1);
                    if (edgew[v1][v2] <= ww.size()) ww[edgew[v1][v2]-1]--;
                } else ww[0] = 2;
                cs.emplace_back(ww, OracleBin(l, ws.lit2(), ws.get_id()));
            }
        }
    }
    std::sort(cs.begin(), cs.end());
    /* print_cs_ordering(cs); */
    return cs;
}

namespace {
// Recursive model rotation (Marques-Silva & Lynce, SAT'11). M satisfies every
// active clause but C_i, so C_i is needed. Flipping a var of C_i gives M';
// if M' falsifies exactly one active clause C_k, then F_active \ {C_k} does
// not imply C_k, and as F_active only loses clauses, C_k stays needed: its
// SAT call can be skipped, and M' is rotated in turn.
class SparsifyRotator {
public:
    enum : uint8_t { untested = 0, kept = 1, removed = 2, proven = 3 };

    SparsifyRotator(const vector<vector<int>>& _cls, uint32_t _nvars) :
        cls(_cls), nvars(_nvars), occ(2*(_nvars+1)), val(_nvars+1, 0), truecnt(_cls.size(), 0),
        state(_cls.size(), untested), is_dirty(_nvars+1, 1)
    {
        for (uint32_t v = 1; v <= nvars; v++) dirty.push_back(v);
        for (uint32_t j = 0; j < cls.size(); j++) {
            for (int l: cls[j]) {
                occ[l].push_back(j);
                truecnt[j] += is_true(l);
            }
            num_false += truecnt[j] == 0;
        }
    }

    void set_removed(uint32_t j) {
        if (state[j] != removed && truecnt[j] == 0) num_false--;
        state[j] = removed;
        mark_dirty(j);
    }

    // model(v) is the value of var v in 1..nvars. Returns false if the model
    // is not as expected, then nothing is proven.
    template<class F> bool rotate(uint32_t i, F model) {
        sync(model);
        if (num_false != 1 || truecnt[i] != 0) return false;
        dfs(i);
        // One flip in clause i may give a model of all clauses: seed from it
        for (int l: cls[i]) {
            const uint32_t v = sspp::VarOf(l);
            flip(v);
            const bool model = num_false == 0;
            if (model) seed_here();
            flip(v);
            if (model) break;
        }
        return true;
    }

    // From a model of all non-removed clauses, proves needed every clause that
    // is the only one a single flip falsifies, and rotates on from there.
    template<class F> bool seed(F model) {
        sync(model);
        if (num_false != 0) return false;
        seed_here();
        return true;
    }

    // val is a model of all non-removed clauses. Only checks dirty vars: the
    // others' check finds what it did the last time.
    void seed_here() {
        track = false;
        for (uint32_t v: dirty) {
            is_dirty[v] = 0;
            flip(v);
            if (num_false == 1) {
                const int now_false = val[v] ? sspp::NegLit(v) : sspp::PosLit(v);
                for (uint32_t k: occ[now_false]) {
                    if (truecnt[k] != 0 || state[k] == removed) continue;
                    if (state[k] == untested) {
                        state[k] = proven;
                        num_proven++;
                        newly_proven.push_back(k);
                        dfs(k);
                    }
                    break;
                }
            }
            flip(v);
        }
        dirty.clear();
        track = true;
    }

    const vector<vector<int>>& cls;
    const uint32_t nvars;
    vector<vector<uint32_t>> occ;
    vector<uint8_t> val;
    vector<uint32_t> truecnt;
    vector<uint8_t> state;
    vector<uint32_t> newly_proven;
    uint64_t work = 0;
    uint32_t num_proven = 0;
    uint32_t num_false = 0; // clauses not removed and falsified by val

private:
    template<class F> void sync(F model) {
        for (uint32_t v = 1; v <= nvars; v++) if (val[v] != model(v)) flip(v);
        work += nvars;
    }

    // val falsifies exactly clause i
    void dfs(uint32_t i) {
        const bool track_before = track;
        track = false;
        frames.clear();
        frames.push_back({i, 0, 0});
        while (!frames.empty()) {
            Frame& f = frames.back();
            if (f.flipped) { flip(f.flipped); f.flipped = 0; }
            if (f.at == cls[f.c].size()) { frames.pop_back(); continue; }
            const int l = cls[f.c][f.at++];
            const uint32_t v = sspp::VarOf(l);
            flip(v);
            uint32_t num_false = 0;
            uint32_t k = 0;
            for (uint32_t j: occ[sspp::Neg(l)]) {
                if (truecnt[j] == 0 && state[j] != removed) { num_false++; k = j; }
            }
            if (num_false == 1 && state[k] == untested) {
                state[k] = proven;
                num_proven++;
                newly_proven.push_back(k);
                f.flipped = v;
                frames.push_back({k, 0, 0});
            } else flip(v);
        }
        track = track_before;
    }

    // A var's seed check depends on its value and on the clauses it is the
    // only true literal of: mark it when either changes
    bool track = true;
    vector<uint8_t> is_dirty;
    vector<uint32_t> dirty;
    void mark_dirty(uint32_t j) {
        for (int l: cls[j]) {
            const uint32_t v = sspp::VarOf(l);
            if (!is_dirty[v]) { is_dirty[v] = 1; dirty.push_back(v); }
        }
        work += cls[j].size();
    }

    struct Frame { uint32_t c; uint32_t at; uint32_t flipped; };
    vector<Frame> frames;

    bool is_true(int l) const { return val[sspp::VarOf(l)] == sspp::IsPos(l); }
    void flip(uint32_t v) {
        val[v] ^= 1;
        const int now_true = val[v] ? sspp::PosLit(v) : sspp::NegLit(v);
        for (uint32_t j: occ[now_true]) {
            const uint32_t c = truecnt[j]++;
            if (c == 0 && state[j] != removed) num_false--;
            if (track && c == 1) mark_dirty(j);
        }
        for (uint32_t j: occ[sspp::Neg(now_true)]) {
            const uint32_t c = --truecnt[j];
            if (c == 0 && state[j] != removed) num_false++;
            if (track && c == 1) mark_dirty(j);
        }
        if (track && !is_dirty[v]) { is_dirty[v] = 1; dirty.push_back(v); }
        work += occ[now_true].size() + occ[sspp::Neg(now_true)].size();
    }
};
}

bool Solver::oracle_sparsify(bool fast)
{
    assert(!frat->enabled() || frat->del_reasons_enabled());
    if (!bnns.empty()) return okay(); //Oracle is only given the clauses
    execute_inprocess_strategy(false, "sub-impl, occ-backw-sub, must-renumber");
    if (!okay()) return okay() ;
    if (nVars() < 10) return okay();
    if (!conf.oracle_dump.empty()) dump_for_oracle(fast ? "oracle-sparsify-fast" : "oracle-sparsify");
    SimpStatsScope simp_stats_scope(this, "oracle-sparsify");

    double my_time = cpu_time();
    uint32_t removed = 0;
    uint32_t removed_bin = 0;
    auto cs = order_clauses_for_oracle();
    const uint32_t tot_cls = long_irred_cls.size() + bin_tri.irred_bins;
    assert(cs.size() == tot_cls);
    //dump_cls_oracle("debug.xt", cs);

    // The "+tot_cls" is for indicator variables
    sspp::oracle::Oracle oracle(nVars()+tot_cls, {});
    LemmaLog lemmas(*frat, clause_id, nVars());
    if (frat->enabled()) oracle.SetProof(&lemmas);
    /* oracle.SetStrictMode(true); */
    oracle.SetVerbosity(2);
    vector<sspp::Lit> tmp;
    vector<vector<sspp::Lit>> cls;
    for(uint32_t i = 0; i < cs.size(); i++) {
        const auto& c = cs[i];
        tmp.clear();
        if (!c.binary) {
            Clause& cl = *cl_alloc.ptr(c.off);
            for(auto const& l: cl) assert(l.var() < nVars());
            for(auto const& l: cl) tmp.push_back(orclit(l));
        } else {
            const OracleBin& b = c.bin;
            assert(b.l1.var() < nVars());
            assert(b.l2.var() < nVars());
            tmp.push_back(orclit(b.l1));
            tmp.push_back(orclit(b.l2));
        }
        // Indicator variable
        tmp.push_back(orclit(Lit(nVars()+i, false)));
        if (frat->enabled()) oracle.AddClauseWithID(tmp, c.binary ? c.bin.ID : cl_alloc.ptr(c.off)->stats.id);
        else oracle.AddClause(tmp, false);
        cls.push_back(tmp);
    }
    vector<vector<int>> cls_no_ind;
    if (conf.oracle_rotate) {
        cls_no_ind.reserve(cls.size());
        for (const auto& cl: cls) cls_no_ind.emplace_back(cl.begin(), cl.end()-1);
    }
    SparsifyRotator rot(cls_no_ind, nVars());
    uint32_t rot_bad_model = 0;
    uint32_t pre_proven = 0;
    vector<int8_t> assumps_map(nVars()+tot_cls+1, 2);
    CCNROraclePre ccnr(solver);
    ccnr.init(cls, nVars()+tot_cls, &assumps_map);
    const double build_time = cpu_time() - my_time;

    // Set all assumptions to FALSE, i.e. all clauses are active
    vector<int> assumps_changed;
    for (uint32_t i = 0; i < tot_cls; i++) {
        auto l = orclit(Lit(nVars()+i, true));
        oracle.SetAssumpLit(l, false);
        assumps_map[sspp::VarOf(l)] = sspp::IsPos(l);
        assumps_changed.push_back(sspp::VarOf(l));
    }

    //It may be kept as redundant, then with a new ID
    auto log_removed = [&](const OracleDat& c) {
        int32_t id;
        vector<Lit> lits;
        if (c.binary) {
            id = c.bin.ID;
            lits = {c.bin.l1, c.bin.l2};
        } else {
            const Clause& cl = *cl_alloc.ptr(c.off);
            id = cl.stats.id;
            lits.assign(cl.begin(), cl.end());
        }
        const int32_t new_id = ++clause_id;
        if (conf.oracle_removed_is_learnt || fast) *frat << add << new_id << lits << fratchain << id << fin;
        *frat << del << id << lits << fratchain << oracle.GetChain() << fin;
        if (c.binary) {
            find_watched_of_bin(watches, lits[0], lits[1], false, id).set_ID(new_id);
            find_watched_of_bin(watches, lits[1], lits[0], false, id).set_ID(new_id);
        } else cl_alloc.ptr(c.off)->stats.id = new_id;
    };

    // Now try to remove clauses one-by-one
    uint32_t last_printed = 0;
    uint32_t ccnr_useful = 0;
    uint32_t unknown = 0;
    int64_t mems_for_vivif = solver->conf.global_timeout_multiplier*633LL*1000LL*1000LL * solver->conf.oracle_mult/20.0;
    int64_t mems_before_vivif = mems_for_vivif/20;
    int64_t mems = solver->conf.global_timeout_multiplier*100LL*1000LL*1000LL * solver->conf.oracle_mult;
    if (fast) mems /= 3;
    int64_t mems_per_call = solver->conf.global_timeout_multiplier*333LL*1000LL*1000LL * solver->conf.oracle_mult;
    if (fast) mems_per_call /= 3;
    sspp::oracle::TriState ret;
    // A clause proven needed stays needed as clauses get removed: keep it right
    // away, so its indicator stays out of the clauses the oracle learns
    auto keep_proven = [&]() {
        for (uint32_t k: rot.newly_proven) {
            auto l = orclit(Lit(nVars()+k, true));
            oracle.SetAssumpLit(l, true);
            assumps_map[sspp::VarOf(l)] = sspp::IsPos(l);
            assumps_changed.push_back(sspp::VarOf(l));
        }
        rot.newly_proven.clear();
    };
    if (conf.oracle_rotate) {
        ret = oracle.Solve({}, false, mems);
        if (ret.isTrue()) {
            const bool ok = rot.seed([&](uint32_t v) { return (uint8_t)oracle.GetPhase(v); });
            assert(ok);
            rot_bad_model += !ok;
            keep_proven();
        }
    }
    // Cheap SAT calls for the clauses from `from` on: one that proves a clause
    // needed keeps it at once, shortening the clauses learnt from then on
    uint64_t tot_lits = 0;
    for (const auto& cl: cls_no_ind) tot_lits += cl.size();
    const int64_t pre_mems = 10*tot_lits;
    const int64_t trigger_mems = (int64_t)conf.oracle_pre_trigger*tot_lits;
    bool pre_done = !conf.oracle_rotate;
    auto prove_ahead = [&](uint32_t from) {
        vector<sspp::Lit> neg;
        for (uint32_t j = from; j < tot_cls; j++) {
            if (rot.state[j] != SparsifyRotator::untested) continue;
            if (oracle.getStats().mems > mems_per_call/2) break;
            const auto ind = orclit(Lit(nVars()+j, false));
            oracle.SetAssumpLit(ind, false);
            neg.clear();
            for (const int l: cls_no_ind[j]) neg.push_back(sspp::Neg(l));
            if (oracle.Solve(neg, false, pre_mems).isTrue()) {
                rot.state[j] = SparsifyRotator::proven;
                rot.num_proven++;
                pre_proven++;
                rot.newly_proven.push_back(j);
                const bool ok = rot.rotate(j, [&](uint32_t v) { return (uint8_t)oracle.GetPhase(v); });
                assert(ok);
                rot_bad_model += !ok;
                keep_proven();
            } else oracle.SetAssumpLit(sspp::Neg(ind), false);
        }
    };
    for (uint32_t i = 0; i < tot_cls; i++) {
        if ((10*i)/(tot_cls) != last_printed) {
            verb_print(1, "[oracle-sparsify] done with " << ((10*i)/(tot_cls))*10 << " %"
                << " oracle mems: " << print_value_kilo_mega(oracle.getStats().mems)
                << " ccnr useful: " << (double)ccnr_useful/(double)i*100.0 << "%"
                << " T: " << (cpu_time()-my_time));
            last_printed = (10*i)/(tot_cls);
        }

        if (conf.oracle_rotate && rot.state[i] == SparsifyRotator::proven) {
            rot.state[i] = SparsifyRotator::kept;
            continue;
        }

        // Try removing this clause, making its indicator TRUE (i.e. removed)
        {
            auto l = orclit(Lit(nVars()+i, false));
            oracle.SetAssumpLit(l, false);
            assumps_map[sspp::VarOf(l)] = sspp::IsPos(l);
            assumps_changed.push_back(sspp::VarOf(l));
        }

        tmp.clear();
        const auto& c = cs[i];
        if (!c.binary) {
            Clause& cl = *cl_alloc.ptr(c.off);
            for(auto const& l: cl) tmp.push_back(orclit(~l));
        } else {
            tmp.push_back(orclit(~(c.bin.l1)));
            tmp.push_back(orclit(~(c.bin.l2)));
        }

        for(const auto& l: tmp) {
            assumps_map[sspp::VarOf(l)] = sspp::IsPos(l);
            assumps_changed.push_back(sspp::VarOf(l));
        }
        ccnr.adjust_assumps(assumps_changed);
        assumps_changed.clear();
        int ret_ccnr = ccnr.run(6000);
        /* int ret_ccnr = false; */
        for(const auto& l: tmp) {
            assumps_map[sspp::VarOf(l)] = 2;
            assumps_changed.push_back(sspp::VarOf(l));
        }
        if (ret_ccnr) {
            verb_print(3, "[oracle-sparsify] ccnr-oracle determined SAT");
            ccnr_useful++;
            ret = sspp::oracle::TriState(true);
        } else {
            verb_print(3, "[oracle-sparsify] ccnr-oracle UNKNOWN");
            if (!pre_done) {
                // An expensive call: first prove what cheap calls can, then retry
                ret = oracle.Solve(tmp, false, std::min(mems, trigger_mems));
                if (ret.isUnknown()) {
                    pre_done = true;
                    // Needed means needed with all clauses on, clause i too
                    const auto ind = orclit(Lit(nVars()+i, false));
                    oracle.SetAssumpLit(sspp::Neg(ind), false);
                    prove_ahead(i+1);
                    if (rot.state[i] == SparsifyRotator::proven) {
                        // kept already
                        rot.state[i] = SparsifyRotator::kept;
                        continue;
                    }
                    oracle.SetAssumpLit(ind, false);
                    ret = oracle.Solve(tmp, false, mems);
                }
            } else ret = oracle.Solve(tmp, false, mems);
            if (ret.isUnknown()) {
                /*out of time*/
                unknown++;
                goto fin;
            }
        }

        if (ret.isTrue()) {
            if (conf.oracle_rotate) {
                rot.state[i] = SparsifyRotator::kept;
                bool ok;
                if (ret_ccnr) {
                    const auto& sol = ccnr.get_sol();
                    ok = rot.rotate(i, [&](uint32_t v) { return (uint8_t)(sol[v] == 1); });
                } else {
                    ok = rot.rotate(i, [&](uint32_t v) { return (uint8_t)oracle.GetPhase(v); });
                }
                assert(ok);
                rot_bad_model += !ok;
                keep_proven();
            }
            // We need this clause, can't remove
            auto l = orclit(Lit(nVars()+i, true));
            oracle.SetAssumpLit(l, true);
            assumps_map[sspp::VarOf(l)] = sspp::IsPos(l);
            assumps_changed.push_back(sspp::VarOf(l));
        } else {
            assert(ret.isFalse());
            // We can freeze(!) this clause to be disabled.
            auto l = orclit(Lit(nVars()+i, false));
            oracle.SetAssumpLit(l, true);
            if (conf.oracle_rotate) rot.set_removed(i);
            removed++;
            if (!c.binary) {
                Clause& cl = *cl_alloc.ptr(c.off);
                assert(!cl.stats.marked_clause);
                cl.stats.marked_clause = 1;
            } else {
                removed_bin++;
                Lit lit1 = c.bin.l1;
                Lit lit2 = c.bin.l2;
                find_watched_of_bin(watches, lit1, lit2, false, c.bin.ID).mark_bin_cl();
                find_watched_of_bin(watches, lit2, lit1, false, c.bin.ID).mark_bin_cl();
            }
            if (frat->enabled()) log_removed(c);
        }
        /* if (oracle.getStats().mems > mems_before_vivif) { */
        /*     oracle.Vivify(mems_for_vivif/10); */
        /*     mems_before_vivif = oracle.getStats().mems+mems_for_vivif; */
        /* } */

        if (oracle.getStats().mems > mems_per_call) {
            verb_print(1, "[oracle-sparsify] too many mems in oracle, aborting");
            goto fin;
        }
    }

    fin:
    for (const auto& l: oracle.GetLearnedUnits(nVars())) {
        const Lit lit = orc_to_lit(l);
        if (value(lit.var()) == l_Undef) {
            const vector<int32_t> id = {frat->enabled() ? oracle.GetUnitID(sspp::VarOf(l)) : 0};
            if (!fully_enqueue_this(lit, id[0] ? &id : nullptr)) return false;
        }
    }
    if (fast) conf.oracle_removed_is_learnt = true;
    uint32_t bin_red_added = 0;
    uint32_t bin_irred_removed = 0;
    for(auto& ws: watches) {
        uint32_t j = 0;
        for(uint32_t i = 0; i < ws.size(); i++) {
            if (ws[i].is_bnn()) {
                ws[j++] = ws[i];
                continue;
            }
            if (ws[i].is_bin()) {
                if (!ws[i].bin_cl_marked()) {
                    ws[j++] = ws[i];
                    continue;
                }
                bin_irred_removed++;
                if (conf.oracle_removed_is_learnt) {
                    ws[i].unmark_bin_cl();
                    ws[i].setReallyRed();
                    bin_red_added++;
                    ws[j++] = ws[i];
                }
                continue;
            }
            if (ws[i].is_clause()) {
                Clause* cl = cl_alloc.ptr(ws[i].get_offset());
                if (conf.oracle_removed_is_learnt || !cl->stats.marked_clause) ws[j++] = ws[i];
                continue;
            }
        }
        ws.shrink(ws.size()-j);
    }
    bin_tri.red_bins+=bin_red_added/2;
    bin_tri.irred_bins-=bin_irred_removed/2;

    uint32_t j = 0;
    for(uint32_t i = 0; i < long_irred_cls.size(); i++) {
        ClOffset off = long_irred_cls[i];
        Clause* cl = cl_alloc.ptr(off);
        if (!cl->stats.marked_clause) {
            long_irred_cls[j++] = long_irred_cls[i];
        } else {
            lit_stats.irred_lits -= cl->size();
            if (conf.oracle_removed_is_learnt) {
                cl->stats.marked_clause = false;
                lit_stats.red_lits += cl->size();
                long_red_cls[0].push_back(off);
                cl->stats.which_red_array = 0;
                cl->is_red = true;
            } else {
                cl_alloc.clauseFree(off);
            }
        }
    }
    long_irred_cls.resize(j);

    verb_print(1, "[oracle-sparsify] removed: " << removed
        << " of which bin: " << removed_bin
        << " tot considered: " << tot_cls
        << " ccnr useful: " << ccnr_useful
        << " oracle uknown: " << unknown
        << " cache useful: " << std::setprecision(0) << std::fixed
        << safe_div(oracle.getStats().cache_useful, oracle.getStats().total_cache_lookups)*100.0 << "%"
        << std::setprecision(2)
        << " learnt-units: " << oracle.getStats().learned_units
        << " T: " << (cpu_time()-my_time) << " (of which buildT: " << build_time << ")");
    verb_print(1, "[oracle-sparsify] oracle"
        << " decisions: " << print_value_kilo_mega(oracle.getStats().decisions)
        << " props: " << print_value_kilo_mega(oracle.getStats().propagations)
        << " conflicts: " << print_value_kilo_mega(oracle.getStats().conflicts)
        << " avg learnt sz: " << safe_div(oracle.getStats().learned_lits, oracle.getStats().learned_clauses)
        << " rotation-proven: " << rot.num_proven << " pre-proven: " << pre_proven << " rot-work: " << print_value_kilo_mega(rot.work)
        << " rot-bad-model: " << rot_bad_model
        << " restarts: " << print_value_kilo_mega(oracle.getStats().restarts)
        << " mems: " << print_value_kilo_mega(oracle.getStats().mems));

    return solver->okay();
}
