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

#include "clausecleaner.h"
#include <algorithm>
#include "clauseallocator.h"
#include "constants.h"
#include "frat.h"
#include "solver.h"
#include "sqlstats.h"
#include "solvertypesmini.h"
#include "xor.h"

using namespace CMSat;

//#define DEBUG_CLEAN

ClauseCleaner::ClauseCleaner(Solver* _solver) :
    solver(_solver)
{
}

bool ClauseCleaner::satisfied(const Watched& watched, Lit lit)
{
    assert(watched.is_bin());
    return solver->value(lit) == l_True
        || solver->value(watched.lit2()) == l_True;
}

void ClauseCleaner::clean_binary_implicit(
    const Watched* i
    , Watched*& j
    , const Lit lit
) {
    if (satisfied(*i, lit)) {
        //Only delete once
        if (lit < i->lit2()) {
            (*solver->frat) << del << (i->red() ? redcl : irredcl) << i->get_id() << lit << i->lit2() << fin;
        }

        if (i->red()) impl_data.remLBin++;
        else {
            impl_data.remNonLBin++;
            if (solver->value(lit) == l_Undef) solver->mark_elim_cand(lit);
            if (solver->value(i->lit2()) == l_Undef) solver->mark_elim_cand(i->lit2());
        }
    } else {
        if (solver->value(i->lit2()) != l_Undef || solver->value(lit) != l_Undef
        ) {
            cout << "ERROR binary during cleaning has non-l_Undef "
            << " Bin clause: " << lit << " " << i->lit2() << endl
            << " values: " << solver->value(lit)
            << " " << solver->value(i->lit2())
            << endl;
        }

        assert(solver->value(i->lit2()) == l_Undef);
        assert(solver->value(lit) == l_Undef);
        *j++ = *i;
    }
}

void ClauseCleaner::clean_implicit_watchlist(
    watch_subarray& watch_list
    , const Lit lit
) {
    Watched* i = watch_list.begin();
    Watched* j = i;
    for (Watched* end2 = watch_list.end(); i != end2; i++) {
        if (i->is_clause() || i->is_bnn()) {
            *j++ = *i;
            continue;
        }

        if (i->is_bin()) {
            clean_binary_implicit(i, j, lit);
            continue;
        }
    }
    watch_list.shrink_(i - j);
}

void ClauseCleaner::clean_implicit_clauses()
{
    verb_print(15, "cleaning implicit clauses");

    assert(solver->decision_level() == 0);
    impl_data = ImplicitData();
    const size_t end = solver->watches.size();
    constexpr size_t prefetch_distance = 2;
    for (size_t ws_lit = 0; ws_lit < end; ws_lit++) {
        // Prefetch a few watchlists ahead to hide memory latency.
        const size_t prefetch_at = ws_lit + prefetch_distance;
        if (prefetch_at < end && !solver->watches[Lit::toLit(prefetch_at)].empty()) {
            solver->watches.prefetch(prefetch_at);
        }

        watch_subarray ws = solver->watches[Lit::toLit(ws_lit)];
        if (ws.empty()) continue;

        clean_implicit_watchlist(ws, Lit::toLit(ws_lit));
    }
    impl_data.update_solver_stats(solver);

    #ifdef DEBUG_IMPLICIT_STATS
    solver->check_implicit_stats();
    #endif
}

//return True if it's to be removed.
bool ClauseCleaner::clean_bnn(BNN& bnn, uint32_t bnn_idx) {
    verb_print(15,"Cleaning BNN: " << bnn);

    uint32_t i = 0;
    uint32_t j = 0;
    for(; i < bnn.size(); i++) {
        Lit l = bnn[i];
        if (solver->value(l) == l_Undef) {
            bnn[j++] = bnn[i];
            continue;
        }
        removeWBNN(solver->watches, l, bnn_idx);
        removeWBNN(solver->watches, ~l, bnn_idx);

        if (solver->value(l) == l_False) {
            //nothing
        } else if (solver->value(l) == l_True) {
            bnn.cutoff--;
        }
    }
    bnn.resize(j);

    if (!bnn.set && solver->value(bnn.out) != l_Undef) {
        removeWBNN(solver->watches, bnn.out, bnn_idx);
        removeWBNN(solver->watches, ~bnn.out, bnn_idx);
        if (solver->value(bnn.out) == l_False) {
            for (auto& l: bnn) {
                //the watches hold which literal is the input, so they flip, too
                removeWBNN(solver->watches, l, bnn_idx);
                removeWBNN(solver->watches, ~l, bnn_idx);
                l = ~l;
            }
            for (const auto& l: bnn) {
                solver->watches[l].push(Watched(bnn_idx, WatchType::watch_bnn_t, bnn_pos_t));
                solver->watches[~l].push(Watched(bnn_idx, WatchType::watch_bnn_t, bnn_neg_t));
            }
            bnn.cutoff = (int32_t)bnn.size()+1-bnn.cutoff;
        }
        bnn.set = true;
        bnn.out = lit_Undef;
    }

    //bnn_to_cnf() propagates, so the counters must be right by then
    bnn.undefs = bnn.size();
    bnn.ts = 0;

    lbool ret = solver->bnn_eval(bnn);
    if (ret != l_Undef) {
        if (ret == l_False) {
            solver->ok = false;
            return true;
        }
        //remove
        return true;
    }

    //translate into clauses
    if (solver->bnn_to_cnf(bnn)) {
        return true;
    }

    //cannot be removed
    return false;
}

void ClauseCleaner::clean_bnns_inter(vector<BNN*>& bnns)
{
    assert(solver->decision_level() == 0);
    assert(solver->prop_at_head());
    verb_print(15, "Cleaning BNNs");

    for (uint32_t i = 0; i < bnns.size() && solver->okay(); i++) {
        BNN* bnn = solver->bnns[i];
        if (!bnn || bnn->isRemoved)
            continue;

        if (clean_bnn(*bnn, i)) {
            for(const auto& l: *bnn) {
                solver->watches.smudge(l);
                solver->watches.smudge(~l);
            }
            if (bnn->out != lit_Undef) {
                solver->watches.smudge(bnn->out);
                solver->watches.smudge(~bnn->out);
            }
            bnn->isRemoved = true;
        }
        if (solver->okay()) solver->ok = solver->propagate<false>().isnullptr();
    }
}

void ClauseCleaner::clean_clauses_inter(vector<ClOffset>& cs)
{
    assert(solver->decision_level() == 0);
    assert(solver->prop_at_head());
    verb_print(15, "Cleaning clauses in vector<ClOffset>");

    size_t kept = 0;
    for (size_t at = 0; at < cs.size(); at++) {
        if (at + 1 < cs.size()) {
            cmsat_prefetch(solver->cl_alloc.ptr(cs[at + 1]));
        }

        const ClOffset off = cs[at];
        Clause& cl = *solver->cl_alloc.ptr(off);

        const Lit orig_lit1 = cl[0];
        const Lit orig_lit2 = cl[1];
        const auto orig_size = cl.size();
        const bool red = cl.red();

        if (clean_clause(cl)) {
            solver->watches.smudge(orig_lit1);
            solver->watches.smudge(orig_lit2);
            cl.set_removed();
            if (red) solver->lit_stats.red_lits -= orig_size;
            else solver->lit_stats.irred_lits -= orig_size;
            delayed_free.push_back(off);
        } else {
            cs[kept++] = off;
        }
    }
    cs.resize(kept);
}

bool ClauseCleaner::clean_clause(Clause& cl)
{
    assert(cl.size() > 2);
    (*solver->frat) << deldelay << cl << fin;
    solver->chain.clear();

    #ifdef SLOW_DEBUG
    uint32_t num_false_begin = 0;
    Lit l1 = cl[0];
    Lit l2 = cl[1];
    num_false_begin += solver->value(cl[0]) == l_False;
    num_false_begin += solver->value(cl[1]) == l_False;
    #endif

    Lit *i, *j, *end;
    uint32_t num = 0;
    for (i = j = cl.begin(), end = i + cl.size();  i != end; i++, num++) {
        lbool val = solver->value(*i);
        if (val == l_Undef) {
            *j++ = *i;
            continue;
        }

        if (val == l_True) {
            (*solver->frat) << findelay;
            if (!cl.red())
                for(const Lit l: cl)
                    if (solver->value(l) == l_Undef) solver->mark_elim_cand(l);
            return true;
        } else {
            solver->chain.push_back(solver->unit_cl_IDs[i->var()]);
        }
    }

    if (i != j) {
        const auto orig_ID = cl.stats.id;
        INC_ID(cl);
        cl.shrink(i-j);
        if (!cl.red()) for(const Lit l: cl) solver->mark_elim_cand(l);
        //strict hint order: unit IDs first, the original clause's ID last
        *solver->frat << add << cl << fratchain << solver->chain << orig_ID << fin << findelay;
    } else {
        solver->frat->forget_delay();
    }

    assert(cl.size() != 0);
    assert(cl.size() != 1);
    assert(cl.size() > 1);
    assert(solver->value(cl[0]) == l_Undef);
    assert(solver->value(cl[1]) == l_Undef);

    #ifdef SLOW_DEBUG
    //no l_True, so first 2 of orig must have been l_Undef
    if (num_false_begin != 0) {
        cout << "val " << l1 << ":" << solver->value(l1) << endl;
        cout << "val " << l2 << ":" << solver->value(l2) << endl;
    }
    assert(num_false_begin == 0 && "Propagation wasn't full? Watch lit was l_False and clause wasn't satisfied");
    #endif

    if (i != j) {
        cl.set_strengthened();
        if (cl.size() == 2) {
            solver->attach_bin_clause(cl[0], cl[1], cl.red(), cl.stats.id);
            return true;
        } else {
            if (cl.red()) {
                solver->lit_stats.red_lits -= i-j;
            } else {
                solver->lit_stats.irred_lits -= i-j;
            }
        }
    }

    return false;
}

void ClauseCleaner::ImplicitData::update_solver_stats(Solver* solver)
{
    for(const BinaryClause& bincl: toAttach) {
        assert(solver->value(bincl.get_lit1()) == l_Undef);
        assert(solver->value(bincl.get_lit2()) == l_Undef);
        solver->attach_bin_clause(bincl.get_lit1(),
                                  bincl.get_lit2(),
                                  bincl.is_red(),
                                  bincl.get_id());
    }

    assert(remNonLBin % 2 == 0);
    assert(remLBin % 2 == 0);
    solver->bin_tri.irred_bins -= remNonLBin/2;
    solver->bin_tri.red_bins -= remLBin/2;
}

void ClauseCleaner::clean_clauses_pre()
{
    assert(solver->watches.get_smudged_list().empty());
    assert(delayed_free.empty());
}

void ClauseCleaner::clean_clauses_post()
{
    for(ClOffset off: delayed_free) solver->free_cl(off);
    delayed_free.clear();
}

void ClauseCleaner::clean_bnns_post()
{
    for(BNN*& bnn: solver->bnns) {
        if (bnn && bnn->isRemoved) {
            free(bnn);
            bnn = nullptr;
        }
    }
}

// Force cleans everything, recursively
bool ClauseCleaner::remove_and_clean_all() {
    double my_time = cpu_time();
    assert(solver->okay());
    assert(solver->prop_at_head());
    assert(solver->decision_level() == 0);
    frat_func_start();

    size_t last_trail = numeric_limits<size_t>::max();
    while(solver->okay() && last_trail != solver->trail_size()) {
        last_trail = solver->trail_size();
        solver->ok = solver->propagate<false>().isnullptr();
        if (!solver->okay()) break;
        if (!clean_all_xor_clauses()) break;

        clean_implicit_clauses();
        clean_clauses_pre();
        clean_bnns_inter(solver->bnns);
        if (!solver->okay()) break;

        clean_clauses_inter(solver->long_irred_cls);
        for(auto& lredcls: solver->long_red_cls) clean_clauses_inter(lredcls);
        solver->clean_occur_from_removed_clauses_only_smudged();
        clean_clauses_post();
        clean_bnns_post();
    }

    #ifndef NDEBUG
    if (solver->okay()) {
        //Once we have cleaned the watchlists
        //no watchlist whose lit is set may be non-empty
        for (size_t ws_lit = 0; ws_lit < solver->watches.size(); ws_lit++) {
            const Lit lit = Lit::toLit(ws_lit);
            if (solver->value(lit) != l_Undef) {
                const auto& wl = solver->watches[lit];
                if (!wl.empty()) {
                    cout << "ERROR watches size: " << wl.size() << endl;
                    for (const auto& w: wl) {
                        cout << "ERROR w: " << w << endl;
                    }
                }
                assert(wl.empty());
            }
        }
    }
    #endif

    verb_print(2, "[clean]" << solver->conf.print_times(cpu_time() - my_time));
    frat_func_end();
    return solver->okay();
}


bool ClauseCleaner::clean_one_xor(Xor& x, const uint32_t at, const bool attached) {
    if (solver->frat->enabled()) assert(x.xid != 0);
    frat_func_start();
    del_xor_reason(x);
    *solver->frat << deldelayx << x << fin;

    bool rhs = x.rhs;
    size_t i = 0;
    size_t j = 0;
    uint32_t orig[2] = {x[x.watched[0]], x[x.watched[1]]};

    i = 0;
    j = 0;
    solver->chain.clear();
    solver->chain.push_back(x.xid);
    for(size_t size = x.size(); i < size; i++) {
        uint32_t var = x[i];
        if (solver->value(var) != l_Undef) {
            rhs ^= solver->value(var) == l_True;
            solver->chain.push_back(solver->unit_cl_XIDs[var]);
        }
        else x[j++] = var;
    }
    if (j < x.size()) {
        x.rhs = rhs;
        x.resize(j);
        if (!(j == 0 && rhs == false)) {
            x.xid = ++solver->clauseXID;
            *solver->frat << addx << x; solver->add_chain(); *solver->frat << fin;
        } else {
            // empty satisfied XOR should simply be removed
        }
        *solver->frat << findelay;

        if (x.size() <= 2) {
            if (attached) {
                removeWXCl(solver->gwatches, orig[0], at);
                removeWXCl(solver->gwatches, orig[1], at);
            }
        } else if (attached) {
            for(int i2: {0, 1}) {
                if (x.watched[i2] < x.size() && x[x.watched[i2]] == orig[i2]) continue;
                for(uint32_t i3 = 0; i3 < x.size(); i3++)
                    if (x[i3] == orig[i2]) {x.watched[i2] = i3; break;}
            }
        }
    } else solver->frat->forget_delay();

    switch(x.size()) {
        case 0:
            if (x.rhs == true) {
                solver->ok = false;
                *solver->frat << implyclfromx << ++solver->clause_id << fratchain << x.xid << fin;
                set_unsat_cl_id(solver->clause_id);
            }
            frat_func_end();
            return false;
        case 1:
        case 2:{
            assert(solver->okay());
            solver->add_xor_clause_inter(vars_to_lits(x), x.rhs, true, x.xid);
            frat_func_end();
            return false;
        }
        default:
            frat_func_end();
            return true;
    }
}

bool ClauseCleaner::clean_all_xor_clauses() {
    assert(solver->okay());
    assert(solver->decision_level() == 0);

    size_t last_trail = numeric_limits<size_t>::max();
    while(last_trail != solver->trail_size()) {
        last_trail = solver->trail_size();
        if (!clean_xor_clauses(solver->xorclauses, true)) return false;
        solver->ok = solver->propagate<false>().isnullptr();
    }
    return solver->okay();
}

// Returns okay(), it can lead to UNSAT
bool ClauseCleaner::clean_xor_clauses(vector<Xor>& xors, const bool attached) {
    assert(solver->ok);

    size_t last_trail = numeric_limits<size_t>::max();
    while(last_trail != solver->trail_size()) {
        last_trail = solver->trail_size();
        for(size_t i = 0, size = xors.size(); i < size; i++) {
            Xor& x = xors[i];
            if (x.trivial()) continue;

            const bool keep = clean_one_xor(x, i, attached);
            if (!keep) x = Xor();
            if (!solver->okay()) return false;
        }
        solver->ok = solver->propagate<false>().isnullptr();
    }
    if (!attached) {
        uint32_t j = 0;
        for(uint32_t i = 0; i < xors.size(); i++) {
            if (xors[i].trivial()) {
                del_xor_reason(xors[i]);
                if (xors[i].xid != 0) *solver->frat << delx << xors[i] << fin;
                continue;
            }
            xors[j++] = xors[i];
        }
        xors.resize(j);
    }
    return solver-> okay();
}

//returns TRUE if removed or solver is UNSAT
bool ClauseCleaner::full_clean(Clause& cl)
{
    (*solver->frat) << deldelay << cl << fin;
    const int32_t orig_id = cl.stats.id;
    solver->chain.clear();

    Lit *i = cl.begin();
    Lit *j = i;
    for (Lit *end = cl.end(); i != end; i++) {
        if (solver->value(*i) == l_True) {
            return true;
        }

        if (solver->value(*i) == l_Undef) {
            *j++ = *i;
        } else if (solver->frat->enabled()) {
            solver->chain.push_back(solver->unit_cl_IDs[i->var()]);
        }
    }

    if (i != j) {
        cl.shrink(i-j);
        INC_ID(cl);
        (*solver->frat) << add << cl << fratchain << solver->chain << orig_id << fin << findelay;
    } else {
        solver->frat->forget_delay();
        return false;
    }

    if (cl.size() == 0) {
        set_unsat_cl_id(cl.stats.id);
        solver->ok = false;
        return true;
    }

    if (cl.size() == 1) {
        if (solver->frat->enabled()) solver->enqueue_registered_unit<true>(cl[0], cl.stats.id);
        else solver->enqueue<true>(cl[0]);
        return true;
    }

    if (cl.size() == 2) {
        solver->attach_bin_clause(cl[0], cl[1], cl.red(), cl.stats.id);
        return true;
    }

    return false;
}
