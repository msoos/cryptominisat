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
#include "solver.h"
#include "occsimplifier.h"
#include "solvertypesmini.h"
#include <cstdint>
#include "varreplacer.h"
#ifdef USE_CADIBACK
#include "cadiback.h"
#endif

using namespace CMSat;

inline int orclit(const Lit x) {
    return (x.sign() ? ((x.var()+1)*2+1) : (x.var()+1)*2);
}

inline Lit orc_to_lit(int x) {
    uint32_t var = x/2-1;
    bool neg = x&1;
    return Lit(var, neg);
}

#ifdef USE_CADIBACK
// The irredundant clauses in cadiback's format: each clause 0-terminated. ids: if not null, their IDs
static void build_cadiback_cnf(Solver* s, vector<int>& cnf, uint64_t& num_lits, vector<int32_t>* ids) {
    cnf.clear();
    num_lits = 0;
    for(auto const& off: s->long_irred_cls) {
        Clause* cl = s->cl_alloc.ptr(off);
        for(auto const& l1: *cl) {
            num_lits++;
            cnf.push_back(s->PICOLIT(l1));
        }
        cnf.push_back(0);
        if (ids) ids->push_back(cl->stats.id);
    }
    for(uint32_t i = 0; i < s->nVars()*2; i++) {
        Lit l1 = Lit::toLit(i);
        for(auto const& w: s->watches[l1]) {
            if (!w.is_bin() || w.red()) continue;
            const Lit l2 = w.lit2();
            if (l1 > l2) continue;

            num_lits+=2;
            cnf.push_back(s->PICOLIT(l1));
            cnf.push_back(s->PICOLIT(l2));
            cnf.push_back(0);
            if (ids) ids->push_back(w.get_id());
        }
    }
    for(uint32_t i = 0; i < s->nVars(); i++) {
        if (s->value(i) == l_Undef) continue;
        cnf.push_back(s->PICOLIT(Lit(i, s->value(i) == l_False)));
        cnf.push_back(0);
        if (ids) ids->push_back(s->unit_cl_IDs[i]);
    }
}

// Every clause that CaDiCaL derives goes to our log, with our IDs
class CadiBackLog : public CadiBack::Proof {
public:
    CadiBackLog(Frat& _frat, int32_t& _clause_id) : frat(_frat), clause_id(_clause_id) {}
    void input(const int64_t id, const size_t nth) override { set(id, inputs.at(nth)); }
    void derived(const int64_t id, const vector<int>& cl, const vector<int64_t>& chain) override {
        lits.clear();
        for(const int l: cl) lits.push_back(Lit(std::abs(l)-1, l < 0));
        frat << add << lemmacl << ++clause_id << lits << fratchain;
        for(const int64_t h: chain) frat << ours(h);
        frat << fin;
        set(id, clause_id);
    }
    int32_t ours(const int64_t id) const { return ids.at(id); }

    vector<int32_t> inputs; // our IDs of the clauses in cnf

private:
    void set(const int64_t id, const int32_t our_id) {
        if ((size_t)id >= ids.size()) ids.resize(id+1, 0);
        ids[id] = our_id;
    }
    Frat& frat;
    int32_t& clause_id;
    vector<int32_t> ids; // by the ID of CaDiCaL
    vector<Lit> lits;
};

// With a proof, the IDs of what cadiback returned
struct BackboneIDs {
    const CadiBackLog* log = nullptr;
    CadiBack::ProofIDs ids;

    const vector<int32_t>* hint(const int64_t id) {
        if (!log || !id) return nullptr;
        tmp = {log->ours(id)};
        return &tmp;
    }

private:
    vector<int32_t> tmp;
};

static void add_implied(Solver* solver, const vector<Lit>& lits, const bool red, const vector<int32_t>* hint) {
    [[maybe_unused]] const auto ret = solver->add_clause_int(lits, red, nullptr, true, nullptr, true, lit_Undef, false, false, hint);
    assert(ret == nullptr);
}

static vector<vector<sspp::Lit>> build_ccnr_cls(Solver* s) {
    // A local search solver only sees the clauses we hand it. An XOR would be
    // invisible to it
    assert(s->xorclauses.empty());
    assert(s->gmatrices.empty());

    vector<vector<sspp::Lit>> cls;
    vector<sspp::Lit> tmp;
    for(auto const& off: s->long_irred_cls) {
        tmp.clear();
        Clause* cl = s->cl_alloc.ptr(off);
        for(auto const& l1: *cl) tmp.push_back(orclit(l1));
        cls.push_back(tmp);
    }
    for(uint32_t i = 0; i < s->nVars()*2; i++) {
        Lit l1 = Lit::toLit(i);
        for(auto const& w: s->watches[l1]) {
            if (!w.is_bin() || w.red()) continue;
            const Lit l2 = w.lit2();
            if (l1 > l2) continue;
            cls.push_back({orclit(l1), orclit(l2)});
        }
    }
    for(uint32_t i = 0; i < s->nVars(); i++) {
        if (s->value(i) == l_Undef) continue;
        cls.push_back({orclit(Lit(i, s->value(i) == l_False))});
    }
    return cls;
}

// Vars that differ between local search models cannot be backbone, so cadiback
// need not test them.
#ifdef SLOW_DEBUG
// ccnr is only handed the irredundant clauses, so it can hardly fail on those.
// Red and XOR are the real safeguard: a solution falsifying one means the clause
// does not follow from the irredundant set, or that we fed ccnr the wrong thing.
static void check_ccnr_sol(Solver* solver, const vector<int8_t>& sol) {
    assert(sol.size() == solver->nVars()+1);
    auto live = [&](const uint32_t v) { return solver->var_data[v].removed == Removed::none; };
    auto sat = [&](const Lit l) { return sol[l.var()+1] == (l.sign() ? 0 : 1); };

    for(uint32_t v = 0; v < solver->nVars(); v++) {
        if (!live(v) || solver->value(v) == l_Undef) continue;
        // we gave ccnr a unit for each of these
        assert(sat(Lit(v, solver->value(v) == l_False)));
    }

    auto check_long = [&](const vector<ClOffset>& cs, const char* what) {
        for(const ClOffset off: cs) {
            const Clause& cl = *solver->cl_alloc.ptr(off);
            bool skip = false;
            bool is_sat = false;
            for(const Lit l: cl) {
                if (!live(l.var())) { skip = true; break; }
                if (sat(l)) is_sat = true;
            }
            if (skip || is_sat) continue;
            std::cout << "ERROR: ccnr sol falsifies " << what << " clause: " << cl << std::endl;
            assert(false);
        }
    };
    check_long(solver->long_irred_cls, "irred");
    for(const auto& tier: solver->long_red_cls) check_long(tier, "red");

    for(uint32_t i = 0; i < solver->nVars()*2; i++) {
        const Lit l1 = Lit::toLit(i);
        if (!live(l1.var())) continue;
        for(const auto& w: solver->watches[l1]) {
            if (!w.is_bin()) continue;
            const Lit l2 = w.lit2();
            if (l1 > l2 || !live(l2.var())) continue;
            if (sat(l1) || sat(l2)) continue;
            std::cout << "ERROR: ccnr sol falsifies " << (w.red() ? "red" : "irred")
                << " bin clause: " << l1 << " " << l2 << std::endl;
            assert(false);
        }
    }

    for(const Xor& x: solver->xorclauses) {
        bool skip = false;
        bool parity = false;
        for(const uint32_t v: x) {
            if (!live(v)) { skip = true; break; }
            parity ^= (sol[v+1] == 1);
        }
        if (skip || parity == x.rhs) continue;
        std::cout << "ERROR: ccnr sol falsifies xor: " << x << std::endl;
        assert(false);
    }
}
#endif

static vector<int> ccnr_drop_cands(Solver* solver, uint64_t& num_cls) {
    const double ccnr_time = cpu_time();
    vector<vector<sspp::Lit>> cls = build_ccnr_cls(solver);
    num_cls = cls.size();
    vector<int8_t> assump_map(solver->nVars()+1, 2);
    CCNROraclePre ccnr(solver);
    ccnr.init(cls, solver->nVars(), &assump_map);
    cls.clear(); // ccnr copied them
    cls.shrink_to_fit();

    vector<int> sols_found(solver->nVars()+1, -1);
    uint32_t ccnr_sols_found = 0;
    for(uint32_t nsols = 0; nsols < 10; nsols++) {
        // Local search is bimodal: over mccomp23/24 it finds all 10 models on
        // 83% of the instances and none on 13%, the latter burning ~23s each
        if (nsols == 2 && ccnr_sols_found == 0) break;
        ccnr.reinit();
        bool ret = ccnr.run(solver->conf.backbone_ccnr_mems_limitM*1000LL*1000LL);
        verb_print(3, "[backbone-ccnr] sol found: " << ret);
        if (!ret) continue;
        ccnr_sols_found++;
        const auto& sol = ccnr.get_sol();
        SLOW_DEBUG_DO(check_ccnr_sol(solver, sol));
        for(uint32_t v = 1; v <= solver->nVars(); v++) {
            if (sols_found[v] == -1) {
                sols_found[v] = sol[v];
                continue;
            }
            if (sols_found[v] == sol[v]) continue;
            sols_found[v] = 2;
        }
    }

    vector<int> drop_cands; // off by one, as in cadiback (i.e. vars start with 1)
    for(uint32_t i = 1; i <= solver->nVars(); i++) {
        if (sols_found[i] == 2) drop_cands.push_back(i);
    }
    verb_print(1, "[backbone-simpl] ccnr sols: " << ccnr_sols_found << " drop_cands: " << drop_cands.size()
            << " T: " << std::fixed << std::setprecision(2)
            << cpu_time()-ccnr_time);
    return drop_cands;
}

static bool add_backbone_units(Solver* solver, const vector<int>& learned_units, BackboneIDs& ids) {
    for(size_t i = 0; i < learned_units.size(); i++) {
        const int l = learned_units[i];
        if (l == 0) continue;
        const Lit lit = Lit(abs(l)-1, l < 0);
        if (solver->value(lit.var()) != l_Undef) continue;
        if (solver->var_data[lit.var()].removed != Removed::none) continue;
        add_implied(solver, {lit}, false, ids.log ? ids.hint(ids.ids.backbone[i]) : nullptr);
        if (!solver->okay()) return false;
    }
    return true;
}

static uint32_t add_backbone_eq_lits(Solver* solver, const vector<pair<int, int>>& eqLits, BackboneIDs& ids) {
    uint32_t num_eq_added = 0;
    for(size_t i = 0; i < eqLits.size(); i++) {
        const auto& p = eqLits[i];
        const auto id = ids.log ? ids.ids.eqlits[i] : pair<int64_t, int64_t>();
        const Lit lit1 = Lit(abs(p.first)-1, p.first < 0);
        const Lit lit2 = Lit(abs(p.second)-1, p.second < 0);
        add_implied(solver, {~lit1, lit2}, true, ids.hint(id.first));
        add_implied(solver, {lit1, ~lit2}, true, ids.hint(id.second));
        verb_print(4, "[backbone-simpl] added eq clause: " << lit1 << " = " << lit2);
        num_eq_added++;
    }
    return num_eq_added;
}

// Stops early if a clause makes us UNSAT, so the caller must re-check okay().
static uint32_t add_backbone_bins(Solver* solver, const vector<int>& learned_bins, BackboneIDs& ids) {
    uint32_t num_bins_added = 0;
    vector<Lit> tmp;
    bool ignore = false;
    size_t at = 0;
    for(const auto& l: learned_bins) {
        if (l == 0) {
            const auto hint = ids.log ? ids.hint(ids.ids.red_cls[at++]) : nullptr;
            if (!ignore) {
                assert(tmp.size() == 2);
                add_implied(solver, tmp, true, hint);
                num_bins_added++;
                if (!solver->okay()) return num_bins_added;
            }
            ignore = false;
            tmp.clear();
            continue;
        }
        const Lit lit = Lit(abs(l)-1, l < 0);
        if (solver->var_data[lit.var()].removed != Removed::none) {ignore = true; continue;}
        if (solver->value(lit.var()) != l_Undef) {ignore = true; continue;}
        tmp.push_back(lit);
    }
    return num_bins_added;
}

bool Solver::backbone_simpl(int64_t orig_max_confl, bool /*cmsgen*/,
        bool& backbone_done)
{
    if (!okay()) return okay();
    if (nVars() == 0) return okay();
    // ccnr and cadiback are both only given the clauses, so they cannot see an
    // XOR and would compute the backbone of a formula that is not ours
    if (!xorclauses.empty() || !gmatrices.empty()) {
        verb_print(1, COLRED << "WARNING: BACKBONE SKIPPED, THE SYSTEM CONTAINS XORS"
                << " (" << xorclauses.size() << " xor clauses, "
                << gmatrices.size() << " matrices)" << COLDEF);
        return okay();
    }
    if (!bnns.empty()) return okay(); //same for BNNs
    SimpStatsScope simp_stats_scope(this, "backbone-simpl");
    const double my_time = cpu_time();

    vector<int> cnf;
    uint64_t num_lits = 0;
    CadiBackLog log(*frat, clause_id);
    BackboneIDs ids;
    const bool logged = frat->enabled() && frat->del_reasons_enabled();
    if (logged) ids.log = &log;
    build_cadiback_cnf(this, cnf, num_lits, logged ? &log.inputs : nullptr);
    const double build_time = cpu_time() - my_time;

    uint64_t num_cls = 0;
    const double ccnr_start_time = cpu_time();
    vector<int> drop_cands = ccnr_drop_cands(this, num_cls);
    const double ccnr_time = cpu_time() - ccnr_start_time;

    vector<int> learned_units;
    vector<int> learned_bins;
    verb_print(1, "[backbone-simpl] cadiback called with -- lits: " << num_lits
            << " num cls: " << num_cls << " num vars: " << nVars());
    vector<pair<int, int>> eqLits;
    bool backbone_limit_hit = false;
    const double cadiback_start_time = cpu_time();
    const int verb = std::max(0, conf.verbosity-1);
    const int res = logged ?
        CadiBack::doit(cnf, verb, drop_cands, learned_units, learned_bins, eqLits,
            orig_max_confl, &backbone_limit_hit, conf.prefix, log, ids.ids) :
        CadiBack::doit(cnf, verb, drop_cands, learned_units, learned_bins, eqLits,
            orig_max_confl, &backbone_limit_hit, conf.prefix);
    const double cadiback_time = cpu_time() - cadiback_start_time;
    uint32_t num_units = trail_size();
    uint32_t num_bins_added = 0;
    uint32_t num_eq_added = 0;
    if (res == 10) {
        if (add_backbone_units(this, learned_units, ids)) {
            num_eq_added = add_backbone_eq_lits(this, eqLits, ids);
            num_bins_added = add_backbone_bins(this, learned_bins, ids);
            if (okay() && !backbone_limit_hit) backbone_done = true;
        }
    } else if (res != 0) {
        // res == 20 means UNSAT, res == 0 means limit hit (not an error)
        *frat << add << ++clause_id;
        if (const auto hint = ids.hint(ids.ids.empty)) *frat << fratchain << *hint;
        *frat << fin;
        set_unsat_cl_id(clause_id);
        ok = false;
    }
    // The T-s below are disjoint, and add up to the total T
    verb_print(1, "[backbone-simpl] res: " << res
            <<  " num units added: " << trail_size() - num_units
            <<  " num eq added: " << num_eq_added
            <<  " num bins: " << num_bins_added
            << std::fixed << std::setprecision(2)
            << " buildT: " << build_time
            << " ccnrT: " << ccnr_time
            << " cadibackT: " << cadiback_time
            << " T: " << cpu_time() - my_time);
    return okay();
}
#else
bool Solver::backbone_simpl(int64_t /*orig_max_confl*/, bool /*cmsgen*/,
        bool& /*backbone_done*/)
{
    verb_print(1, "[backbone-simpl] built with NOCADICAL, skipping");
    return okay();
}
#endif

size_t Solver::num_long_irred_cls_anywhere() const
{
    size_t n = long_irred_cls.size();
    if (occsimplifier != nullptr) n += occsimplifier->num_long_irred_linked_in();
    return n;
}

void Solver::detach_and_free_all_irred_cls()
{
    for(auto& ws: watches) {
        uint32_t j = 0;
        for(uint32_t i = 0; i < ws.size(); i++) {
            if (ws[i].is_bin()) {
                if (ws[i].red()) ws[j++] = ws[i];
                continue;
            }
            assert(!ws[i].is_bnn());
            assert(ws[i].is_clause());
            Clause* cl = cl_alloc.ptr(ws[i].get_offset());
            if (cl->red()) ws[j++] = ws[i];
        }
        ws.resize(j);
    }
    bin_tri.irred_bins = 0;
    for(auto& c: long_irred_cls) free_cl(c);
    long_irred_cls.clear();
    lit_stats.irred_lits = 0;
    cl_alloc.consolidate(this, true);
}
