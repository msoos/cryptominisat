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

#include "constants.h"
#include "time_mem.h"
#include <unordered_set>
#include <cassert>
#include <iomanip>
#include <cmath>
#include <algorithm>
#include <iostream>

#include "occsimplifier.h"
#include "clause.h"
#include "solver.h"
#include "clausecleaner.h"
#include "solutionextender.h"
#include "varreplacer.h"
#include "varupdatehelper.h"
#include "completedetachreattacher.h"
#include "subsumestrengthen.h"
#include "reducedb.h"
#include "watchalgos.h"
#include "clauseallocator.h"
#include "subsumeimplicit.h"
#include "sqlstats.h"
#include "datasync.h"
#include "watched.h"
#include "xorfinder.h"
#include "gatefinder.h"
#include "sweeper.h"
#include "trim.h"
extern "C" {
#include "kitten.h"
}


using namespace CMSat;
using std::cout;
using std::endl;
using std::unique;

OccSimplifier::OccSimplifier(Solver* _solver):
    solver(_solver)
    , seen(solver->seen)
    , seen2(solver->seen2)
    , to_clear(solver->to_clear)
    , velim_order(VarOrderLt(var_elim_complexity))
{
    sub_str = new SubsumeStrengthen(this, solver);

    tmp_bin_cl.resize(2);
}

OccSimplifier::~OccSimplifier()
{
    delete sub_str;
    delete gate_finder;
    delete sweeper;
    if (kit) kitten_release(kit);
}

bool OccSimplifier::sweep()
{
    //Kissat's sweepeffort: a share of all propagation work since the last
    //sweep, floored at mineffort; the absolute limit only caps it
    const int64_t rel = solver->conf.sweep_effort
        * (double)(solver->all_bogoprops() - sweep_last_all_props);
    sweep_last_all_props = solver->all_bogoprops();
    sweep_time_limit = std::min<int64_t>(sweep_time_limit,
        std::max<int64_t>(rel, solver->conf.sweep_min_effortM*1000LL*1000LL));
    limit_to_decrease = &sweep_time_limit;
    if (!sweeper) sweeper = new Sweeper(this, solver);
    if (!sweeper->sweep()) return false;
    if (!clear_vars_from_cls_that_have_been_set()) return false;
    if (!sub_str_with_added_long_and_bin(false)) return false;
    solver->clean_occur_from_removed_clauses_only_smudged();
    free_clauses_to_free();
    return solver->okay();
}

void OccSimplifier::new_var(const uint32_t /*orig_outer*/)
{
    n_occurs.resize(n_occurs.size() + 2, 0);
    if (solver->conf.sampling_vars_set) {
        sampling_vars_occsimp.push_back(false);
    }
}

void OccSimplifier::new_vars(size_t n)
{
    n_occurs.resize(n_occurs.size() + n*2, 0);
    if (solver->conf.sampling_vars_set) {
        sampling_vars_occsimp.resize(sampling_vars_occsimp.size() + n, false);
    }
}

void OccSimplifier::save_on_var_memory()
{
    clauses.clear();
    clauses.shrink_to_fit();
    elimed_cls_lits.shrink_to_fit();

    cl_to_free_later.shrink_to_fit();

    elim_calc_need_update.shrink_to_fit();
    elimed_cls.shrink_to_fit();
}

void OccSimplifier::print_elimed_clauses_reverse() const
{
    for (auto it = elimed_cls.rbegin(); it != elimed_cls.rend(); ++it) {
        size_t at = 1;
        while (at < it->size()) {
            Lit l = it->at(at, elimed_cls_lits);
            if (l == lit_Undef) {
                cout << "elimed clause (internal number):";
                for (size_t i = 0; i < it->size(); i++) {
                    cout << it->at(i, elimed_cls_lits) << " ";
                }
                cout << endl;
            }
            at++;
        }

        cout << "dummy elimed clause for var (internal number) "
             << it->at(0, elimed_cls_lits).var() << endl;
    }
}

uint32_t OccSimplifier::dump_elimed_clauses(std::ostream* outfile) const
{
    uint32_t num_cls = 0;
    for (const auto& elimed: elimed_cls) {
        if (elimed.toRemove) continue;
        for (size_t i = 0; i < elimed.size(); i++) {
            //It's elimed on this variable
            if (i == 0) continue;

            Lit l = elimed.at(i, elimed_cls_lits);
            if (outfile != nullptr) {
                if (l == lit_Undef) *outfile << " 0" << endl;
                else *outfile << l << " ";
            }
            if (l == lit_Undef) num_cls++;
        }
    }
    return num_cls;
}

vector<vector<Lit>> OccSimplifier::get_elimed_clauses_for(const uint32_t outer_v) {
    build_elimed_map();
    [[maybe_unused]] const uint32_t inter_v = solver->map_outer_to_inter(outer_v);
    assert(solver->var_data[inter_v].removed == Removed::elimed && "Variable must be eliminated");

    const uint32_t at_elimed_cls = blk_var_to_cls[outer_v];
    if (at_elimed_cls == numeric_limits<uint32_t>::max()) return {};

    assert(!elimed_cls[at_elimed_cls].is_xor);

    vector<vector<Lit>> ret;
    vector<Lit> lits;
    size_t bat = 1; // 0th is marker
    while(bat < elimed_cls[at_elimed_cls].size()) {
        Lit l = elimed_cls[at_elimed_cls].at(bat, elimed_cls_lits);
        if (l == lit_Undef) {
            ret.push_back(lits);
            lits.clear();
        } else {
            lits.push_back(l);
        }
        bat++;
    }
    return ret;
}

bool OccSimplifier::get_elimed_clause_at(uint32_t& at,uint32_t& at2,
        vector<Lit>& out, bool& is_xor) const {
    out.clear();
    while(at < elimed_cls.size()) {
        const auto& elimed = elimed_cls[at];
        if (elimed.toRemove) {
            at++;
            continue;
        }
        is_xor = elimed.is_xor;

        while(at2 <  elimed.size()) {
            //It's elimed on this variable
            if (at2 == 0) {
                at2++;
                continue;
            }
            Lit l = elimed.at(at2, elimed_cls_lits);
            if (l == lit_Undef) {
                at2++;
                return true;
            } else out.push_back(l);
            at2++;
        }
        at2 = 0;
        at++;
    }
    return false;
}

void OccSimplifier::extend_model(SolutionExtender* extender)
{
    //Either a variable is not eliminated, or its value is undef
    for(size_t i = 0; i < solver->nVarsOuter(); i++) {
        [[maybe_unused]] const uint32_t outer = solver->map_inter_to_outer(i);
        assert(solver->var_data[i].removed != Removed::elimed
            || (solver->value(i) == l_Undef && solver->model_value(outer) == l_Undef)
        );
    }


    //go through in reverse order
    vector<Lit> lits;
    for (auto it = elimed_cls.rbegin(); it != elimed_cls.rend(); ++it) {
        if (it->toRemove) continue;

        Lit elimed_on = solver->var_replacer->get_lit_replaced_with_outer(it->at(0, elimed_cls_lits));
        size_t at = 1;
        bool satisfied = false;
        lits.clear();
        while (at < it->size()) {
            //built clause, reached marker, "lits" is now valid
            if (it->at(at, elimed_cls_lits) == lit_Undef) {
                if (!satisfied) {
                    [[maybe_unused]] bool var_set;
                    if (!it->is_xor) var_set = extender->add_cl(lits, elimed_on.var());
                    else var_set = extender->add_xor_cl(lits, elimed_on.var());
                    #ifndef DEBUG_VARELIM
                    //all should be satisfied in fact
                    //no need to go any further
                    if (var_set) break;
                    #endif
                }
                satisfied = false;
                lits.clear();

            //Building clause, "lits" is not yet valid
            } else if (!satisfied) {
                Lit l = it->at(at, elimed_cls_lits);
                l = solver->var_replacer->get_lit_replaced_with_outer(l);
                lits.push_back(l);

                //Elimed clause can be skipped, it's satisfied
                if (!it->is_xor && solver->model_value(l) == l_True) satisfied = true;
            }
            at++;
        }
        extender->dummy_elimed(elimed_on.var());
    }
    verb_print(2, "[extend] Extended " << elimed_cls.size() << " var-elim clauses");
}

void OccSimplifier::unlink_clause(
    const ClOffset offset
    , bool do_frat
    , bool allow_empty_watch
    , bool only_set_is_removed
    , std::initializer_list<int32_t> implied_by
) {
    Clause& cl = *solver->cl_alloc.ptr(offset);
    if (do_frat && solver->frat->enabled()) {
        (*solver->frat) << del << cl << fratchain;
        for (const auto& id: implied_by) if (id != 0) *solver->frat << id;
        (*solver->frat) << fin;
    }

    if (!cl.red()) {
        for (const Lit lit: cl) {
            elim_calc_need_update.touch(lit.var());
            CHECK_N_OCCUR_DO(assert(n_occurs[lit.toInt()]>0));
            n_occurs[lit.toInt()]--;
            removed_cl_with_var.touch(lit.var());
            solver->mark_elim_cand(lit);
        }
    }

    if (!only_set_is_removed) {
        for (const Lit lit: cl) {
            if (!(allow_empty_watch && solver->watches[lit].empty())) {
                *limit_to_decrease -= 2*(long)solver->watches[lit].size();
                remove_w_cl(solver->watches[lit], offset);
            }
        }
    } else {
        for (const Lit lit: cl) solver->watches.smudge(lit);
    }
    cl.set_removed();

    if (cl.red()) solver->lit_stats.red_lits -= cl.size();
    else solver->lit_stats.irred_lits -= cl.size();

    if (!only_set_is_removed) solver->free_cl(&cl);
    else cl_to_free_later.push_back(offset);
}

bool OccSimplifier::clean_clause(
    ClOffset offset,
    bool only_set_is_removed)
{
    assert(!solver->frat->something_delayed());
    assert(solver->okay());

    bool satisfied = false;
    Clause& cl = *solver->cl_alloc.ptr(offset);
    assert(!cl.get_removed());
    assert(!cl.freed());
    (*solver->frat) << deldelay << cl << fin;
    const int32_t orig_id = cl.stats.id;
    solver->chain.clear();

    Lit* i = cl.begin();
    Lit* j = cl.begin();
    const Lit* end = cl.end();
    *limit_to_decrease -= (long)cl.size();
    for(; i != end; i++) {
        if (solver->value(*i) == l_Undef) {
            //clean_clause() is called when the clause changed, so this is relevant
            added_cl_to_var.touch(i->var());
            *j++ = *i;
            continue;
        }

        if (solver->value(*i) == l_True) satisfied = true;
        else if (solver->frat->enabled()) {
            solver->chain.push_back(solver->unit_cl_IDs[i->var()]);
        }

        remove_w_cl(solver->watches[*i], offset);
        if (!cl.red()) {
            removed_cl_with_var.touch(i->var());
            solver->mark_elim_cand(*i);
            elim_calc_need_update.touch(i->var());
            n_occurs[i->toInt()]--;
        }
    }
    cl.shrink(i-j);
    cl.recalc_abst_if_needed();

    //Update lits stat
    if (cl.red()) solver->lit_stats.red_lits -= i-j;
    else solver->lit_stats.irred_lits -= i-j;

    if (satisfied) {
        (*solver->frat) << findelay;
        unlink_clause(offset, false, false, only_set_is_removed);
        return true;
    }


    verb_print(6, "-> Clause became after cleaning:" << cl);
    if (i-j > 0) {
        INC_ID(cl);
        (*solver->frat) << add << cl << fratchain << solver->chain << orig_id << fin << findelay;
    } else {
        solver->frat->forget_delay();
    }

    switch(cl.size()) {
        case 0:
            unlink_clause(offset, false, false, only_set_is_removed);
            solver->ok = false;
            return false;

        case 1: {
            if (solver->frat->enabled()) solver->enqueue_registered_unit<false>(cl[0], cl.stats.id);
            else solver->enqueue<false>(cl[0]);
            unlink_clause(offset, false, false, only_set_is_removed);
            solver->ok = solver->propagate_occur<false>(limit_to_decrease);
            return solver->okay();
        }

        case 2: {
            solver->attach_bin_clause(cl[0], cl[1], cl.red(), cl.stats.id);
            if (!cl.red()) {
                added_irred_bin.push_back({cl[0], cl[1], cl.stats.id});
                n_occurs[cl[0].toInt()]++;
                n_occurs[cl[1].toInt()]++;
            }
            unlink_clause(offset, false,  false, only_set_is_removed);
            return true;
        }
        default:
            if (i-j > 0) {
                cl.set_strengthened();
                cl.recalc_abst_if_needed();
                if (!cl.red()) added_long_cl.push_back(offset);
            }
            return true;
    }
}


bool OccSimplifier::complete_clean_clause(Clause& cl)
{
    assert(solver->okay());
    assert(!solver->frat->something_delayed());
    assert(cl.size() > 2);

    (*solver->frat) << deldelay << cl << fin;
    const int32_t orig_id = cl.stats.id;
    solver->chain.clear();

    //Remove all lits from stats
    //we will re-attach the clause either way
    if (cl.red()) solver->lit_stats.red_lits -= cl.size();
    else solver->lit_stats.irred_lits -= cl.size();

    Lit *i = cl.begin();
    Lit *j = i;
    for (Lit *end = cl.end(); i != end; i++) {
        if (solver->value(*i) == l_True) {
            *solver->frat << findelay;
            return false;
        }

        if (solver->value(*i) == l_Undef) {
            *j++ = *i;
        } else if (solver->frat->enabled()) {
            solver->chain.push_back(solver->unit_cl_IDs[i->var()]);
        }
    }
    cl.shrink(i-j);
    cl.recalc_abst_if_needed();

    //Drat
    if (i - j > 0) {
        INC_ID(cl);
        *solver->frat << add << cl << fratchain << solver->chain << orig_id << fin << findelay;
    } else {
        solver->frat->forget_delay();
    }

    switch (cl.size()) {
        case 0: {
            set_unsat_cl_id(cl.stats.id);
            solver->ok = false;
            return false;
        }

        case 1: {
            solver->enqueue<false>(cl[0]);
            *solver->frat << del << cl << fin; // double unit delete
            return false;
        }
        case 2:
            solver->attach_bin_clause(cl[0], cl[1], cl.red(), cl.stats.id);
            return false;

        default:
            return true;
    }
}

struct sort_smallest_first {
    explicit sort_smallest_first(ClauseAllocator& _cl_alloc,
            const vector<uint32_t>* _n_occurs = nullptr) :
        cl_alloc(_cl_alloc), n_occurs(_n_occurs) {}

    uint32_t min_var_occ(const Clause& cl) const
    {
        uint32_t m = numeric_limits<uint32_t>::max();
        for (const Lit l: cl) {
            m = std::min(m, (*n_occurs)[l.toInt()] + (*n_occurs)[(~l).toInt()]);
        }
        return m;
    }

    bool operator()(const Watched& a, const Watched& b) const
    {
        // Bins before clauses
        if (a.is_bin() != b.is_bin()) return a.is_bin();

        if (a.is_bin()) {
            if (a.lit2() != b.lit2()) return a.lit2() < b.lit2();
            return a.get_id() < b.get_id();
        }

        assert(a.is_clause() && b.is_clause());
        const Clause& cl1 = *cl_alloc.ptr(a.get_offset());
        const Clause& cl2 = *cl_alloc.ptr(b.get_offset());
        if (cl1.size() != cl2.size()) return cl1.size() < cl2.size();
        if (n_occurs) {
            const uint32_t m1 = min_var_occ(cl1);
            const uint32_t m2 = min_var_occ(cl2);
            if (m1 != m2) return m1 < m2;
        }
        //not the offset: where a clause lies depends on the build
        return cl1.stats.id < cl2.stats.id;
    }

    ClauseAllocator& cl_alloc;
    const vector<uint32_t>* n_occurs;
};

const vector<uint32_t>* OccSimplifier::tie_occ() const
{
    return solver->conf.varelim_tie_min_occ ? &n_occurs : nullptr;
}

uint64_t OccSimplifier::calc_mem_usage_of_occur(const vector<ClOffset>& toAdd) const
{
    uint64_t mem_usage = 0;
    for (const ClOffset offs: toAdd) {
        Clause* cl = solver->cl_alloc.ptr(offs);

        //*2 because of the overhead of allocation
        mem_usage += cl->size()*sizeof(Watched)*2;
    }

    //Estimate malloc overhead
    mem_usage += solver->num_active_vars()*2*40;

    return mem_usage;
}

void OccSimplifier::print_mem_usage_of_occur(uint64_t mem_usage) const
{
    verb_print(2, "[occ] mem usage for occur "
        << std::setw(6) << mem_usage/(1024ULL*1024ULL) << " MB");
}

void OccSimplifier::print_linkin_data(const LinkInData& link_in_data) const
{
    //Clauses that did not fit the occur lists are invisible to everything the
    //occ phase does -- BVE included, which then silently misses eliminations.
    //Worth verb 1 whenever it actually happens; noise when it does not.
    const bool anything_skipped = link_in_data.cl_not_linked > 0;
    if (solver->conf.verbosity < (anything_skipped ? 1 : 2)) return;

    double val;
    if (link_in_data.cl_linked + link_in_data.cl_not_linked == 0) val = 0;
    else {
        val = float_div(link_in_data.cl_not_linked,
                link_in_data.cl_linked+link_in_data.cl_not_linked)*100.0;
    }

    verb_print(1, "[occ] Not linked in "
    << link_in_data.cl_not_linked << "/" << (link_in_data.cl_linked + link_in_data.cl_not_linked)
    << " (" << std::setprecision(2) << std::fixed << val << " %)");
}


OccSimplifier::LinkInData OccSimplifier::link_in_clauses(
    const vector<ClOffset>& toAdd
    , bool alsoOccur
    , uint32_t max_size
    , int64_t link_in_lit_limit
) {
    LinkInData link_in_data;
    for (const ClOffset offs: toAdd) {
        Clause* cl = solver->cl_alloc.ptr(offs);
        cl->recalc_abst_if_needed();
        assert(cl->abst == calcAbstraction(*cl));
        assert(!cl->red() || cl->stats.glue > 0);

        if (alsoOccur
            && cl->size() < max_size
            && link_in_lit_limit > 0
        ) {
            link_in_clause(*cl);
            link_in_data.cl_linked++;
            link_in_lit_limit -= cl->size();
            clause_lits_added += cl->size();
        } else {
            //assert(cl->red());
            cl->set_occur_linked(false);
            link_in_data.cl_not_linked++;
            std::sort(cl->begin(), cl->end());
        }

        clauses.push_back(offs);
    }

    return link_in_data;
}

bool OccSimplifier::check_varelim_when_adding_back_cl(const Clause* cl) const
{
    bool notLinkedNeedFree = false;
    for (const Lit& l: *cl) {
        //The clause was too long, and wasn't linked in
        //but has been var-elimed, so remove it
        if (!cl->get_occur_linked()
            && solver->var_data[l.var()].removed == Removed::elimed
        ) {
            notLinkedNeedFree = true;
        }

        if (cl->get_occur_linked()
            && solver->var_data[l.var()].removed != Removed::none
        ) {
            std::cerr
            << "ERROR! Clause " << *cl
            << " red: " << cl->red()
            << " contains lit " << l
            << " which has removed status"
            << removed_type_to_string(solver->var_data[l.var()].removed)
            << endl;

            assert(false);
            std::exit(-1);
        }
    }

    return notLinkedNeedFree;
}

void OccSimplifier::check_cls_sanity() {
    if (!solver->okay()) return;
    for (const ClOffset offs: clauses) {
        Clause* cl = solver->cl_alloc.ptr(offs);
        if (cl->get_removed() || cl->freed()) continue;
        assert(!cl->stats.marked_clause);
        if (cl->size() <= 2) cout << "ERROR: too short cl: " << *cl << endl;
        assert(cl->size() > 2);
    }
    for ([[maybe_unused]] const auto& x: solver->xorclauses)
        for ([[maybe_unused]] const auto& v: x) assert(solver->var_data[v].removed == Removed::none);
}

size_t OccSimplifier::num_irred_long_cls_in_occur() const {
    size_t count = 0;
    for (const ClOffset offs: clauses) {
        const Clause* cl = solver->cl_alloc.ptr(offs);
        if (cl->get_removed() || cl->freed() || cl->red()) continue;
        count++;
    }
    return count;
}

void OccSimplifier::add_back_to_solver() {
    solver->clean_occur_from_removed_clauses_only_smudged();
    free_clauses_to_free();

    for (const ClOffset offs: clauses) {
        Clause* cl = solver->cl_alloc.ptr(offs);
        if (cl->get_removed() || cl->freed()) continue;
        assert(!cl->stats.marked_clause);
        assert(cl->size() > 2);

        if (check_varelim_when_adding_back_cl(cl)) {
            //The clause wasn't linked in but needs removal now
            if (cl->red()) solver->lit_stats.red_lits -= cl->size();
            else solver->lit_stats.irred_lits -= cl->size();
            *solver->frat << del << *cl << fin;
            solver->free_cl(cl);
            continue;
        }

        if (!solver->okay()) {
            *solver->frat << del << *cl << fin;
            solver->free_cl(cl);
        } else if (complete_clean_clause(*cl)) {
            solver->attach_clause(*cl);
            if (cl->red()) {
                assert(cl->stats.glue > 0);
                assert(cl->stats.which_red_array < solver->long_red_cls.size());
                solver->long_red_cls[cl->stats.which_red_array].push_back(offs);
            } else {
                solver->long_irred_cls.push_back(offs);
            }
        } else {
            solver->free_cl(cl);
        }
    }
}

void OccSimplifier::remove_all_longs_from_watches() {
    for (auto& ws : solver->watches) {
        auto j = ws.begin();
        for (auto i = ws.begin(), end = ws.end(); i != end; i++) {
            if (i->is_clause()) continue;
            assert(i->is_bin() || i->is_bnn());
            *j++ = *i;
        }
        ws.shrink(ws.end() - j);
    }
}

bool OccSimplifier::only_red_and_idx_occ(const Lit l) const {
    [[maybe_unused]] const auto should_be = n_occurs[l.toInt()];
    uint32_t val = 0;
    for(const auto& w: solver->watches[l]) {
        if (w.is_idx()) continue;
        else if (w.is_bin()) {
            if (!w.red()) val++;
        } else if (w.is_clause()) {
            auto off = w.get_offset();
            const auto cl = solver->cl_alloc.ptr(off);
            if (cl->get_removed()) continue;
            if (!cl->red()) val++;
        } else {
            assert(false);
        }
    }
    assert(should_be == val);
    return val == 0;
}


void OccSimplifier::eliminate_xor_vars()
{
    assert(added_long_cl.empty());
    assert(solver->okay());
    assert(solver->prop_at_head());
    assert(added_irred_bin.empty());
    assert(solver->watches.get_smudged_list().empty());
    assert(cl_to_free_later.empty());
    SLOW_DEBUG_DO(solver->check_no_removed_or_freed_cl_in_watch());
    SLOW_DEBUG_DO(solver->check_all_nonxor_clause_propagated());

    double my_time = cpu_time();
    const int64_t orig_xor_varelim_time_limit = xor_varelim_time_limit;
    auto* old_limit_to_decrease = limit_to_decrease;
    limit_to_decrease = &xor_varelim_time_limit;
    uint32_t elimed = 0;
    vector<Lit> lits;

    vector<uint64_t> incid(solver->nVars(), 0);
    vector<char> deleted(solver->xorclauses.size(), 0);
    set<uint32_t> to_elim;
    set<uint32_t> xvars;
    for(uint32_t i = 0; i < solver->xorclauses.size(); i++) {
        const auto& x = solver->xorclauses[i];
        *limit_to_decrease -= x.size();
        for(const auto& v: x) {
            incid[v]++;
            xvars.insert(v);
            solver->watches[Lit(v, false)].push(Watched(i, WatchType::watch_idx_t));
            solver->watches.smudge(Lit(v, false));
        }
    }
    for(const auto& v: xvars) {
        if (incid[v] == 1 && can_eliminate_var(v, true)
                && only_red_and_idx_occ(Lit(v, false)) && only_red_and_idx_occ(Lit(v, true)))
            to_elim.insert(v);
    }

    while(!to_elim.empty()) {
        const auto var = *to_elim.begin();
        to_elim.erase(var);
        if (!can_eliminate_var(var, true)) continue;
        const Lit lit = Lit(var, false);
        verb_print(3, "xor-bve eliminating var: " << lit);

        //find xor
        Xor* x = nullptr;
        uint32_t at;
        for(const auto& w: solver->watches[lit]) {
            (*limit_to_decrease)--;
            if (!w.is_idx()) continue;
            if (deleted[w.get_idx()]) continue;
            assert(x == nullptr);
            x = &solver->xorclauses[w.get_idx()];
            at = w.get_idx();
        }
        elimed++;
        if (x != nullptr) {
            assert(x != nullptr);
            assert(!x->trivial());
            assert(!x->vars.empty());

            create_dummy_elimed_clause(lit, true);
            if (x->reason_cl_ID != 0) *solver->frat << del << redcl << x->reason_cl_ID <<  x->reason_cl << fin;
            lits.clear();
            for(const auto& v: *x) lits.push_back(Lit(v, false));
            lits[0] ^= !x->rhs;
            add_clause_to_blck(lits, x->xid);
            set_var_as_eliminated(var);
            for(const auto& v: x->vars) {
                (*limit_to_decrease)--;
                assert(incid[v] > 0);
                incid[v]--;
                if (incid[v] == 1 && can_eliminate_var(v, true)
                        && only_red_and_idx_occ(Lit(v, false)) && only_red_and_idx_occ(Lit(v, true)))
                    to_elim.insert(v);
                if (incid[v] == 0) xorclauses_vars[v] = 0;
            }
            deleted[at] = 1;
        }
        rem_cls_from_watch_due_to_varelim(lit, false);
        rem_cls_from_watch_due_to_varelim(~lit, false);
    }
    solver->clean_occur_from_idx_types_only_smudged();

    // Remove the XOR clauses that have been marked deleted
    auto& xs = solver->xorclauses;
    uint32_t j = 0;
    for(uint32_t i = 0; i < xs.size(); i++) if (!deleted[i]) xs[j++] = xs[i];
    xs.resize(j);
    SLOW_DEBUG_DO(for(const auto& x: xs) {
        for(const auto& v: x) assert(solver->var_data[v].removed == Removed::none);
    });
    free_clauses_to_free();

    const double time_used = cpu_time() - my_time;
    const bool time_out = (*limit_to_decrease <= 0);
    const double time_remain =  float_div(*limit_to_decrease, orig_xor_varelim_time_limit);
    verb_print(1,"[occ-xor-bve] elimed: " << elimed << solver->conf.print_times(time_used, time_out));
    if (solver->sql_stats)
        solver->sql_stats->time_passed( solver , "xor-bve" , time_used , time_out , time_remain);
    limit_to_decrease = old_limit_to_decrease;
    assert(solver->okay());
    SLOW_DEBUG_DO(solver->check_no_removed_or_freed_cl_in_watch());
}

void OccSimplifier::eliminate_empty_resolvent_vars()
{
    assert(added_long_cl.empty());
    assert(solver->okay());
    assert(solver->prop_at_head());
    assert(added_irred_bin.empty());

    uint32_t var_elimed = 0;
    double my_time = cpu_time();
    const int64_t orig_empty_varelim_time_limit = empty_varelim_time_limit;
    auto* old_limit_to_decrease = limit_to_decrease;
    limit_to_decrease = &empty_varelim_time_limit;
    assert(cl_to_free_later.empty());
    assert(solver->watches.get_smudged_list().empty());
    if (solver->nVars() == 0) goto end;

    for(size_t var = rnd_uint(solver->mtrand,solver->nVars()-1), num = 0
        ; num < solver->nVars() && *limit_to_decrease > 0
        ; var = (var + 1) % solver->nVars(), num++
    ) {
        assert(var == var % solver->nVars());
        if (!can_eliminate_var(var)) continue;
        const Lit lit = Lit(var, false);
        if (!check_empty_resolvent(lit)) continue;

        create_dummy_elimed_clause(lit);
        rem_cls_from_watch_due_to_varelim(lit);
        rem_cls_from_watch_due_to_varelim(~lit);
        set_var_as_eliminated(var);
        var_elimed++;
    }

    end:
    solver->clean_occur_from_removed_clauses_only_smudged();
    free_clauses_to_free();

    const double time_used = cpu_time() - my_time;
    const bool time_out = (*limit_to_decrease <= 0);
    const double time_remain =  float_div(*limit_to_decrease, orig_empty_varelim_time_limit);
    verb_print(1, "[occ-empty-res] Empty resolvent elimed: " << var_elimed
        << solver->conf.print_times(time_used, time_out));
    if (solver->sql_stats) {
        solver->sql_stats->time_passed(
            solver
            , "empty resolvent"
            , time_used
            , time_out
            , time_remain
        );
    }
    limit_to_decrease = old_limit_to_decrease;
}

bool OccSimplifier::can_eliminate_var(const uint32_t var, bool ignore_xor) const
{
    #ifdef SLOW_DEBUG
    if (solver->conf.sampling_vars_set) {
        assert(var < solver->nVars());
        assert(var < sampling_vars_occsimp.size());
    }
    #endif

    assert(var < solver->nVars());
    if (solver->value(var) != l_Undef ||
        solver->var_data[var].removed != Removed::none ||
        solver->var_inside_assumptions(var) != l_Undef ||
        (!ignore_xor && xorclauses_vars[var]) ||
        ((solver->conf.sampling_vars_set || solver->fast_backw.fast_backw_on) &&
            sampling_vars_occsimp[var])
    ) {
        return false;
    }

    return true;
}

uint32_t OccSimplifier::num_long_irred_linked_in() const { return sum_irred_cls_longs(); }

uint32_t OccSimplifier::sum_irred_cls_longs() const
{
    uint32_t sum = 0;
    for (ClOffset offs: clauses) {
        Clause* cl = solver->cl_alloc.ptr(offs);
        if (cl->freed() || cl->get_removed() || cl->red())
            continue;

        assert(cl->size() > 2);
        sum++;
    }
    return sum;
}

uint32_t OccSimplifier::sum_irred_cls_longs_lits() const
{
    uint32_t sum = 0;
    for (ClOffset offs: clauses) {
        Clause* cl = solver->cl_alloc.ptr(offs);
        if (cl->freed() || cl->get_removed() || cl->red())
            continue;

        assert(cl->size() > 2);
        sum += cl->size();
    }
    return sum;
}

//backward subsumes & strengthens with added long and bin
bool OccSimplifier::sub_str_with_added_long_and_bin(const bool verbose)
{
    assert(solver->okay());
    assert(solver->prop_at_head());

    while (!added_long_cl.empty() || !added_irred_bin.empty()) {
        if (!sub_str->handle_added_long_cl(verbose)) return false;
        assert(solver->okay());
        assert(solver->prop_at_head());

        //NOTE: added_irred_bin CAN CHANGE while this is running!!
        for (size_t i = 0; i < added_irred_bin.size(); i++) {
            tmp_bin_cl[0] = added_irred_bin[i].lit1;
            tmp_bin_cl[1] = added_irred_bin[i].lit2;

            Sub1Ret ret;
            if (!sub_str->backw_sub_str_with_impl(tmp_bin_cl, ret, added_irred_bin[i].id))
                return false;
        }
        added_irred_bin.clear();
    }
    assert(added_long_cl.empty());
    assert(added_irred_bin.empty());

    return solver->okay();
}

bool OccSimplifier::clear_vars_from_cls_that_have_been_set()
{
    assert(solver->okay());
    assert(solver->decision_level() == 0);
    assert(solver->prop_at_head());

    cls_to_clean_tmp.clear();

    // Process a watchlist for a set literal: remove bins, keep long clauses
    // but collect them for cleaning
    auto process_watch = [&](const Lit l) {
        watch_subarray ws = solver->watches[l];
        uint32_t j = 0;
        for (uint32_t i = 0; i < ws.size(); i++) {
            Watched& w = ws[i];
            if (w.is_bin()) {
                removeWBin(solver->watches, w.lit2(), l, w.red(), w.get_id());
                if (w.red()) {
                    solver->bin_tri.red_bins--;
                } else {
                    n_occurs[l.toInt()]--;
                    n_occurs[w.lit2().toInt()]--;
                    elim_calc_need_update.touch(w.lit2());
                    removed_cl_with_var.touch(w.lit2());
                    solver->mark_elim_cand(w.lit2());
                    solver->bin_tri.irred_bins--;
                }
                *(solver->frat) << del << (w.red() ? redcl : irredcl) << w.get_id() << l << w.lit2() << fin;
                continue;
            }

            assert(w.is_clause());
            ws[j++] = w;
            ClOffset offs = w.get_offset();
            Clause* cl = solver->cl_alloc.ptr(offs);
            if (!cl->get_removed() && !cl->freed()) {
                cls_to_clean_tmp.push_back(offs);
            }
        }
        ws.resize(j);
    };

    while (last_trail_cleared < solver->trail_size()) {
        const Lit l = solver->trail_at(last_trail_cleared++);
        elim_calc_need_update.touch(l.var());
        process_watch(l);   // satisfied side
        process_watch(~l);  // falsified side
    }

    for(ClOffset offs: cls_to_clean_tmp) {
        Clause* cl = solver->cl_alloc.ptr(offs);
        if (!cl->get_removed() && !cl->freed()) {
            if (!clean_clause(offs, true)) return false;
        }
    }

    if (!sub_str_with_added_long_and_bin(false)) {
        return false;
    }

    return solver->okay();
}

bool OccSimplifier::mark_and_push_to_added_long_cl_cls_containing(const Lit lit)
{
    watch_subarray_const cs = solver->watches[lit];
    *limit_to_decrease -= (long)cs.size()*2+ 40;
    for (const auto& off : cs) {
        if (off.is_clause()) {
            ClOffset offs = off.get_offset();
            Clause* cl = solver->cl_alloc.ptr(offs);

            //Has already been removed or added to "added_long_cl"
            if (cl->freed() || cl->get_removed() || cl->stats.marked_clause) continue;
            cl->stats.marked_clause = 1;
            added_long_cl.push_back(offs);
        }
    }
    return true;
}

bool OccSimplifier::simulate_frw_sub_str_with_added_cl_to_var()
{
    auto* old_limit_to_decrease = limit_to_decrease;
    limit_to_decrease = &varelim_sub_str_limit;

    //during the mark_and_push_to_added_long_cl_cls_containing() below, we mark the clauses
    //so we don't add the same clause twice
    for(uint32_t i = 0
        ; i < added_cl_to_var.get_touched_list().size()
        && *limit_to_decrease > 0
        && !solver->must_interrupt_asap()
        ; i++
    ) {
        uint32_t var = added_cl_to_var.get_touched_list()[i];
        Lit lit = Lit(var, true);
        if (!sub_str->backw_sub_str_long_with_bins_watch(lit, true)) goto end;
        if (!mark_and_push_to_added_long_cl_cls_containing(lit)) goto end;

        lit = ~lit;
        if (!sub_str->backw_sub_str_long_with_bins_watch(lit, true)) goto end;
        if (!mark_and_push_to_added_long_cl_cls_containing(lit)) goto end;
    }
    added_cl_to_var.clear();

    //here, we clean the marks on the clauses, even in case of timeout/abort
    if (!sub_str_with_added_long_and_bin(false)) goto end;
    SLOW_DEBUG_DO(check_no_marked_clauses());

    end:
    limit_to_decrease = old_limit_to_decrease;
    return solver->okay();
}

void OccSimplifier::check_no_marked_clauses()
{
    for(const auto& off: clauses) {
        Clause* cl = solver->cl_alloc.ptr(off);
        if (!cl->get_removed()) {
            assert(!cl->stats.marked_clause);
        }
    }
}

void OccSimplifier::subs_with_resolvent_clauses()
{
    if (!solver->conf.do_subs_with_resolvent_clauses) return;
    assert(solver->okay());
    assert(solver->prop_at_head());
    double my_time = cpu_time();
    uint64_t removed = 0;
    uint64_t resolvents_checked = 0;
    auto* old_limit_to_decrease = limit_to_decrease;
    limit_to_decrease = &resolvent_sub_time_limit;
    bool timed_out = false;
    for (uint32_t var = 0; var < solver->nVars() && !timed_out; var++) {
        if (solver->value(var) != l_Undef || solver->var_data[var].removed != Removed::none) continue;
        const Lit lit(var, false);
        if (solver->watches[lit].empty() || solver->watches[~lit].empty()) continue;

        const auto& tmp_poss = solver->watches[lit];
        const auto& tmp_negs = solver->watches[~lit];
        int32_t id1;
        int32_t id2;
        for (const auto& pos: tmp_poss) {
            if (timed_out) break;
            *limit_to_decrease -= 3;
            if (pos.is_bin()) {
                if (pos.red()) continue;
                id1 = pos.get_id();
            } else if (pos.is_clause()) {
                const Clause *cl = solver->cl_alloc.ptr(pos.get_offset());
                if (cl->get_removed() || cl->red()) continue;
                id1 = cl->stats.id;
            } else { assert(false); }

            for (const auto& neg: tmp_negs) {
                *limit_to_decrease -= 3;
                if (*limit_to_decrease < 0) { timed_out = true; break; }
                if (neg.is_bin()) {
                    if (neg.red()) continue;
                    id2 = neg.get_id();
                } else if (neg.is_clause()) {
                    const Clause *cl = solver->cl_alloc.ptr(neg.get_offset());
                    if (cl->get_removed() || cl->red()) continue;
                    id2 = cl->stats.id;
                } else { assert(false); }

                if (resolve_clauses(pos, neg, lit)) continue;
                if (solver->satisfied(dummy)) continue;
                // size==1 resolvent could remove a binary, manipulating the watchlist
                // we're iterating over -- skip to avoid memory errors
                if (dummy.size() == 1) continue;

                resolvents_checked++;
                tmp_subs.clear();
                std::sort(dummy.begin(), dummy.end());

                sub_str->find_subsumed(
                    CL_OFFSET_MAX, dummy, calcAbstraction(dummy),
                    tmp_subs, true /*only irred*/);
                for (const auto& sub: tmp_subs) {
                    if (sub.ws.is_bin()) {
                        const auto id3 = sub.ws.get_id();
                        if (id3 == id1 || id3 == id2 || sub.ws.red()) continue;
                        sub_str->remove_binary_cl(sub, {id1, id2});
                        removed++;
                    } else if (sub.ws.is_clause()) {
                        const Clause* cl = solver->cl_alloc.ptr(sub.ws.get_offset());
                        const auto id3 = cl->stats.id;
                        if (id3 == id1 || id3 == id2 || cl->red()) continue;
                        unlink_clause(sub.ws.get_offset(), true, false, true, {id1, id2});
                        removed++;
                    }
                }
            }
        }
    }

    solver->clean_occur_from_removed_clauses_only_smudged();
    free_clauses_to_free();
    verb_print(1, "[occ-resolv-subs] removed: " << removed
        << " checked: " << resolvents_checked
        << " T: " << (cpu_time()-my_time));
    limit_to_decrease = old_limit_to_decrease;
}

bool OccSimplifier::eliminate_vars()
{
    assert(solver->okay());
    assert(solver->prop_at_head());
    assert(added_irred_bin.empty());
    assert(added_long_cl.empty());

    //Set-up
    double my_time = cpu_time();
    size_t vars_elimed = 0;
    size_t went_through = 0;
    time_spent_on_calc_otf_update = 0;
    num_otf_update_until_now = 0;
    int64_t orig_norm_varelim_time_limit = norm_varelim_time_limit;
    auto* old_limit_to_decrease = limit_to_decrease;
    limit_to_decrease = &norm_varelim_time_limit;
    assert(cl_to_free_later.empty());
    assert(solver->watches.get_smudged_list().empty());
    bvestats.clear();
    bvestats.num_calls = 1;

    //Go through the ordered list of variables to eliminate. Note that "grow"
    //(CaDiCaL's elimination bound) is NOT reset here: it persists across calls
    //and only goes up once a pass at the current bound ran to completion.
    int64_t last_elimed = 1;
    bool round_complete = false;
    uint32_t bve_round = 0;
    uint32_t n_cls_last  = sum_irred_cls_longs() + solver->bin_tri.irred_bins;
    uint32_t n_cls_init = n_cls_last;
    uint32_t n_vars_last = solver->get_num_free_vars();

    if (!clear_vars_from_cls_that_have_been_set()) {
        goto end;
    }

    while(varelim_num_limit > 0
        && varelim_linkin_limit_bytes > 0
        && *limit_to_decrease > 0
    ) {
        verb_print(2, "x n vars       : " << solver->get_num_free_vars());
        #ifdef DEBUG_VARELIM
        verb_print(2, "x cls long     : " << sum_irred_cls_longs());
        verb_print(2, "x cls bin      : " << solver->bin_tri.irred_bins);
        verb_print(2, "x long cls lits: " << sum_irred_cls_longs_lits());
        #endif

        last_elimed = 0;
        bve_why.clear();
        uint32_t bve_wave = 0;
        size_t wave_last_through = went_through;
        int64_t wave_last_elimed = 0;
        limit_to_decrease = &norm_varelim_time_limit;
        order_vars_for_elim();
        if (velim_order.size() < 400) {
            for(auto& v: solver->var_data) v.occ_simp_tried = 0;
        }

        added_cl_to_var.clear();
        removed_cl_with_var.touch(Lit(0, false));
        while(!removed_cl_with_var.get_touched_list().empty()
            && *limit_to_decrease > 0
            && !solver->must_interrupt_asap()
            && solver->okay()
        ) {
            assert(solver->prop_at_head());
            removed_cl_with_var.clear();
            update_varelim_complexity_heap();
            while(!velim_order.empty()
                && *limit_to_decrease > 0
                && varelim_num_limit > 0
                && varelim_linkin_limit_bytes > 0
                && solver->okay()
                && !solver->must_interrupt_asap()
            ) {
                assert(solver->prop_at_head());
                assert(limit_to_decrease == &norm_varelim_time_limit);
                uint32_t var = velim_order.removeMin();
                solver->var_data[var].elim_cand = 0;

                //Stats
                *limit_to_decrease -= 20;
                went_through++;

                if (!can_eliminate_var(var)) continue;
                if (maybe_eliminate(var)) {
                    vars_elimed++;
                    varelim_num_limit--;
                    last_elimed++;
                }
                if (!solver->okay()) goto end;
                assert(solver->prop_at_head());

                if (!clear_vars_from_cls_that_have_been_set()) goto end;

                //SUB and STR for newly added long and short cls
                if (!sub_str_with_added_long_and_bin(false)) goto end;

                // This is expensive, only do it if we are in Arjun's E mode
                if (solver->conf.varelim_check_resolvent_subs
                     && !simulate_frw_sub_str_with_added_cl_to_var()) goto end;

                assert(solver->okay());
                assert(solver->prop_at_head());
                update_varelim_complexity_heap();
            }
            assert(solver->prop_at_head());
            assert(added_long_cl.empty());
            assert(added_irred_bin.empty());

            solver->clean_occur_from_removed_clauses_only_smudged();

            verb_print(2, "size of added_cl_to_var    : " << added_cl_to_var.get_touched_list().size());
            verb_print(2, "size of removed_cl_with_var: " << removed_cl_with_var.get_touched_list().size());

            if (!simulate_frw_sub_str_with_added_cl_to_var()) goto end;

            //These WILL ADD VARS BACK even though it's not changed.
            uint32_t re_added = 0;
            for(uint32_t var: removed_cl_with_var.get_touched_list()) {
                if (!can_eliminate_var(var)) continue;
                re_added++;
                var_elim_complexity[var] = heuristicCalcVarElimScore(var);
                velim_order.update(var);
            }
            //A "wave" is one sweep of the elimination heap. The cascade on a
            //circuit CNF lives here: each wave's eliminations touch neighbours
            //that only become eliminable in the next wave. A run that stops
            //after few waves never unrolled the definition chain.
            bve_wave++;
            verb_print(1, "[occ-bve-wave] " << bve_wave
                << " tried " << (went_through - wave_last_through)
                << " elimed " << (last_elimed - wave_last_elimed)
                << " touched " << removed_cl_with_var.get_touched_list().size()
                << " re-added " << re_added
                << " heap " << velim_order.size());
            wave_last_through = went_through;
            wave_last_elimed = last_elimed;

            verb_print(2, "x n vars       : " << solver->get_num_free_vars());
            #ifdef DEBUG_VARELIM
            verb_print(2, "x cls long     : " << sum_irred_cls_longs());
            verb_print(2, "x cls bin      : " << solver->bin_tri.irred_bins);
            verb_print(2, "x long cls lits: " << sum_irred_cls_longs_lits());
            #endif
            verb_print(2, "another run ?");
        }
        #ifdef DEBUG_VARELIM
        verb_print(2, "finished here");
        #endif
        solver->clean_occur_from_removed_clauses_only_smudged();

        uint32_t n_cls_now   = sum_irred_cls_longs() + solver->bin_tri.irred_bins;
        uint32_t n_vars_now  = solver->get_num_free_vars();
        double cl_inc_rate;
        double var_dec_rate;
        {
            //FE_DIVBYZERO is unmasked: clang must not hoist the divisions past the guards
            #if defined(__clang__)
            #pragma clang fp exceptions(maytrap)
            #endif
            cl_inc_rate = n_cls_last != 0 ? (double)n_cls_now / n_cls_last : 2.0;
            var_dec_rate = n_vars_now != 0 ? (double)n_vars_last / n_vars_now : 1.0;
        }
        verb_print((last_elimed > 0 ? 1 : 2),
        "[occ-bve] grow " << grow << " v-elim " << last_elimed
        << " -> " << n_vars_now << " vars " << n_cls_now << " cls"
        << " cl_inc_rate: " << cl_inc_rate << " var_dec_rate: " << var_dec_rate);

        bve_round++;
        verb_print(1, "[occ-bve-round] " << bve_round << " grow " << grow
            << " tried " << print_value_kilo_mega(went_through)
            << " elimed " << last_elimed << " (tot " << vars_elimed << ")"
            << " cls " << n_cls_last << "->" << n_cls_now
            << " (init " << n_cls_init << ", d " << (int64_t)n_cls_now-(int64_t)n_cls_last << ")"
            << " vars " << n_vars_last << "->" << n_vars_now
            << " T: " << std::fixed << std::setprecision(2) << (cpu_time()-my_time));
        if (solver->conf.verbosity) bve_why.print(solver->conf.prefix + "[occ-bve-why] ");

        if (varelim_num_limit < 0
            || varelim_linkin_limit_bytes < 0
            || *limit_to_decrease < 0
        ) {
            verb_print(1, "[occ-bve] stopped varelim due to outage. "
            << " varelim_num_limit: " << print_value_kilo_mega(varelim_num_limit)
            << " varelim_linkin_limit_bytes: " << print_value_kilo_mega(varelim_linkin_limit_bytes)
            << " *limit_to_decrease: " << print_value_kilo_mega(*limit_to_decrease));
        }

        //Only raise the bound once the cheap one is exhausted, as CaDiCaL does.
        //If we ran out of budget the bound stays where it is, and the next call
        //picks up from here instead of starting over at 0.
        round_complete = removed_cl_with_var.get_touched_list().empty()
            && velim_order.empty()
            && varelim_num_limit > 0
            && varelim_linkin_limit_bytes > 0
            && *limit_to_decrease > 0
            && solver->okay()
            && !solver->must_interrupt_asap();
        if (!round_complete) {
            verb_print(1, "[occ-bve-round] incomplete, keeping bound " << grow);
            break;
        }

        if (!solver->conf.non_stop_bve) {
            if (n_cls_now > n_cls_init) {
                verb_print(1, "[occ-bve-round] stop: cls " << n_cls_now
                    << " over init " << n_cls_init);
                break;
            }
            if (cl_inc_rate > var_dec_rate) {
                verb_print(1, "[occ-bve-round] stop: cl_inc_rate " << cl_inc_rate
                    << " > var_dec_rate " << var_dec_rate);
                break;
            }
        }
        n_cls_last = n_cls_now;
        n_vars_last = n_vars_now;

        if ((int)grow >= solver->conf.min_bva_gain) {
            verb_print(1, "[occ-bve-round] stop: grow " << grow
                << " reached min_bva_gain " << solver->conf.min_bva_gain);
            break;
        }
        increase_elim_bound();

        assert(solver->prop_at_head());
        assert(added_long_cl.empty());
        assert(added_irred_bin.empty());
    }

    #ifdef DEBUG_VARELIM
    verb_print(1, "x cls long     : " << sum_irred_cls_longs());
    verb_print(1, "x cls bin      : " << solver->bin_tri.irred_bins);
    verb_print(1, "x long cls lits: " << sum_irred_cls_longs_lits());
    #endif

end:
    if (solver->okay()) {
        assert(solver->prop_at_head());
        assert(added_long_cl.empty());
        assert(added_irred_bin.empty());
        #ifdef SLOW_DEBUG
        check_no_marked_clauses();
        #endif
    }
    solver->clean_occur_from_removed_clauses_only_smudged();
    free_clauses_to_free();

    assert(solver->watches.get_smudged_list().empty());
    const double time_used = cpu_time() - my_time;
    const bool time_out = (*limit_to_decrease <= 0);
    const double time_remain = float_div(*limit_to_decrease, orig_norm_varelim_time_limit);

    verb_print(1, "[occ-bve] tried: " << print_value_kilo_mega(went_through)
        << " v-elim: " << print_value_kilo_mega(vars_elimed)
        << " free-vars: " << solver->get_num_free_vars()
        << " T: " << std::fixed << std::setprecision(2) << time_used
        << " T-out: " << (time_out ? "Y" : "N")
        << " T-r: " << (time_remain*100.0) << "%");
    if (solver->conf.verbosity) run_stats.print_extra_times(solver->conf.prefix.c_str());
    if (solver->sql_stats) {
        solver->sql_stats->time_passed(
            solver
            , "bve"
            , time_used
            , time_out
            , time_remain
        );
    }
    assert(limit_to_decrease == &norm_varelim_time_limit);
    limit_to_decrease = old_limit_to_decrease;

    bvestats.varElimTimeOut += time_out;
    bvestats.timeUsed = cpu_time() - my_time;
    bvestats_global += bvestats;

    return solver->okay();
}

void OccSimplifier::free_clauses_to_free()
{
    for(ClOffset off: cl_to_free_later) {
        Clause* cl = solver->cl_alloc.ptr(off);
        solver->free_cl(cl);
    }
    cl_to_free_later.clear();
}

void OccSimplifier::promote_red_to_irred(Clause& cl)
{
    assert(cl.red());
    STATS_DO(solver->stats_del_cl(&cl));
    cl.make_irred();
    solver->lit_stats.red_lits -= cl.size();
    solver->lit_stats.irred_lits += cl.size();
    if (!cl.get_occur_linked()) {
        link_in_clause(cl);
    } else {
        for(const Lit l: cl) {
            n_occurs[l.toInt()]++;
            elim_calc_need_update.touch(l);
            added_cl_to_var.touch(l);
        }
    }
}

void OccSimplifier::promote_red_bin_to_irred(const vector<Lit>& lits, int32_t id)
{
    solver->bin_tri.red_bins--;
    solver->bin_tri.irred_bins++;
    for (const Lit l : lits) {
        n_occurs[l.toInt()]++;
        elim_calc_need_update.touch(l);
        added_cl_to_var.touch(l);
    }
    find_watched_of_bin(solver->watches, lits[1], lits[0], true, id).setRed(false);
    find_watched_of_bin(solver->watches, lits[0], lits[1], true, id).setRed(false);
}

bool OccSimplifier::fill_occur_and_print_stats()
{
    double my_time = cpu_time();
    remove_all_longs_from_watches();
    if (!fill_occur()) return false;
    sanityCheckElimedVars();
    const double link_in_time = cpu_time() - my_time;
    run_stats.link_in_time += link_in_time;
    if (solver->sql_stats) {
        solver->sql_stats->time_passed_min(
            solver
            , "occur build"
            , link_in_time
        );
    }

    //Print memory usage after occur link-in
    if (solver->conf.verbosity >= 2)
        solver->print_watch_mem_used(rss_mem_used());

    return true;
}

struct OrderByDecreasingIncidence {
    OrderByDecreasingIncidence(const vector<uint32_t>& _n_occurs):
        n_occurs(_n_occurs)
    {
    }
    bool operator()(const uint32_t v1, const uint32_t v2)
    {
        uint32_t v1_occ = n_occurs[Lit(v1, false).toInt()] + n_occurs[Lit(v1, true).toInt()];
        uint32_t v2_occ = n_occurs[Lit(v2, false).toInt()] + n_occurs[Lit(v2, true).toInt()];

        return v1_occ > v2_occ;
    }

    const vector<uint32_t>& n_occurs;
};

struct MyOccSorter
{
    MyOccSorter(const Solver* _solver) :
        solver(_solver)
    {
    }
    bool operator()(const Watched& w1, const Watched& w2)
    {
        if (w2.is_bin())
            return false;

        if (w1.is_bin() && !w2.is_bin())
            return true;

        //both are non-bin
        const Clause* cl1 = solver->cl_alloc.ptr(w1.get_offset());
        const Clause* cl2 = solver->cl_alloc.ptr(w2.get_offset());

        //The other is at least as good, this is removed
        if (cl1->freed() || cl1->get_removed())
            return false;

        //The other is not removed, so it's better
        if (cl2->freed() || cl2->get_removed())
            return true;

        const uint32_t sz1 = cl1->size();
        const uint32_t sz2 = cl2->size();
        return sz1 < sz2;
    }

    const Solver* solver;
};

void OccSimplifier::sort_occurs_and_set_abst()
{
    for(auto& ws: solver->watches) {
        std::sort(ws.begin(), ws.end(), MyOccSorter(solver));

        for(Watched& w: ws) {
            if (w.is_clause()) {
                Clause* cl = solver->cl_alloc.ptr(w.get_offset());
                if (cl->freed() || cl->get_removed()) {
                    w.setElimedLit(lit_Error);
                } else if (cl->size() > solver->conf.max_xor_to_find) {
                    w.setElimedLit(lit_Undef);
                } else {
                    w.setElimedLit(Lit::toLit(cl->abst));
                }
            }
        }
    }
}

vector<OrGate> OccSimplifier::recover_or_gates()
{
    vector<OrGate> or_gates;
    auto orig_trail_size = solver->trail_size();
    gate_finder = new GateFinder(this, solver);

    startup = false;
    double backup = solver->conf.max_occur_red_mb;
    solver->conf.max_occur_red_mb = 0;
    if (!setup()) {
        delete gate_finder;
        gate_finder = nullptr;
        return or_gates;
    }

    gate_finder->find_all();
    or_gates = gate_finder->get_gates();
    gate_finder->cleanup();
    delete gate_finder;
    gate_finder = nullptr;

    solver->conf.max_occur_red_mb = backup;
    finish_up(orig_trail_size);
    return or_gates;
}

uint32_t OccSimplifier::add_cls_to_kitten_definable(const Lit ws_lit) {
    /* assert(seen[ws_lit.var()] == 1); */

    uint32_t added = 0;
    for(const auto& w: solver->watches[ws_lit]) {
        if (w.is_clause()) {
            Clause& cl = *solver->cl_alloc.ptr(w.get_offset());
            assert(!cl.get_removed());
            assert(!cl.red());
            bool only_sampl = true;
            for(const auto& l: cl) {
                if (l.var() != ws_lit.var() && !seen[l.var()]) {
                    only_sampl = false;
                    break;
                }
            }
            if (only_sampl) {
                added++;
                kit_cl_tmp.clear();
                for(const auto& l: cl) {
                    if (l != ws_lit) kit_cl_tmp.push_back(l.toInt());
                }
                bvestats.kitlits_added += kit_cl_tmp.size();
                kitten_clause(kit, kit_cl_tmp.size(), kit_cl_tmp.data());
            }
        } else if (w.is_bin()) {
            if (!w.red()) {
                bool only_sampl = seen[w.lit2().var()];
                if (only_sampl) {
                    added++;
                    bvestats.kitlits_added++;
                    kitten_unit(kit, w.lit2().toInt());
                }
            }
        } else {
            assert(false);
        }
    }
    return added;
}

bool OccSimplifier::elim_var_by_str(uint32_t var, const vector<pair<ClOffset, ClOffset>>& cls)
{
    Lit l(var, false);

    // Remove binaries, add units.
    solver->watches[l].copyTo(poss);
    for(auto const& w: poss) {
        if (!w.is_bin()) continue;

        assert(solver->value(w.lit2()) == l_Undef);
        solver->enqueue<false>(w.lit2());
        solver->ok = solver->propagate_occur<false>(limit_to_decrease);
        if (!solver->okay()) goto end;

        sub_str->remove_binary_cl(OccurClause(l, w));
        if (w.red()) continue;
    }
    solver->watches[~l].copyTo(negs);
    for(auto const& w: negs) {
        if (!w.is_bin()) continue;

        sub_str->remove_binary_cl(OccurClause(~l, w));
        if (w.red()) continue;
        // No need to add the unit, already added above.
    }

    // Add resolvent, remove pair of cls
    for(auto const& p: cls) {
        dummy.clear();
        Clause* cl = solver->cl_alloc.ptr(p.first);
        for(auto const& lit: *cl) {
            if (lit.var() != var) dummy.push_back(lit);
        }
        if (!full_add_clause(dummy, weaken_dummy, nullptr, false)) goto end;
        unlink_clause(p.first);
        unlink_clause(p.second);
    }

    //Remove remaining redundant clauses
    solver->watches[l].copyTo(poss);
    for(auto const& w: poss) {
        assert(w.is_clause());
        assert(solver->cl_alloc.ptr(w.get_offset())->red());
        unlink_clause(w.get_offset());
    }
    solver->watches[~l].copyTo(negs);
    for(auto const& w: negs) {
        assert(w.is_clause());
        assert(solver->cl_alloc.ptr(w.get_offset())->red());
        unlink_clause(w.get_offset());
    }
    assert(solver->watches[l].empty());
    assert(solver->watches[~l].empty());

    end:
    return solver->okay();
}

///UNSAT from kitten means no assignment of the `seen`-marked variables leaves
///`v` free, i.e. `v` is definable by them. l_Undef when we didn't ask.
lbool OccSimplifier::definable_by_kitten(const uint32_t v, DefinableStats& st)
{
    const Lit l = Lit(v, false);
    const uint32_t total = solver->watches[l].size() + solver->watches[~l].size();
    if (total == 0 || (solver->zero_irred_cls(l) && solver->zero_irred_cls(~l))) {
        st.no_occ++;
        return l_Undef;
    }
    if (total > 500) {
        st.too_many_occ++;
        return l_Undef;
    }

    if (!kit) kit = kitten_init();
    kitten_clear(kit);
    uint32_t added = add_cls_to_kitten_definable(l);
    added += add_cls_to_kitten_definable(~l);

    lbool ret = l_Undef;
    if (added == 0) {
        st.no_cls_match++;
    } else {
        st.ran++;
        kitten_set_ticks_limit(kit,
            (uint64_t)solver->conf.picosat_confl_limit * 1000ULL);
        const int kitret = kitten_solve(kit);
        bvestats.kit_ticks += kitten_current_ticks(kit);
        ret = (kitret == 20) ? l_True : l_False;
        if (ret == l_True) st.definable++;
    }
    return ret;
}

vector<uint32_t> OccSimplifier::extend_definable_by_irreg_gate(const vector<uint32_t>& vars)
{
    assert(solver->okay());
    assert(solver->prop_at_head());

    auto orig_trail_sz = solver->trail_size();

    startup = false;
    double backup = solver->conf.max_occur_red_mb;
    solver->conf.max_occur_red_mb = 0;
    if (!setup()) return vars;

    DefinableStats st;
    for(const auto& v: vars) seen[v] = 1;
    auto ret = vars;

    for(uint32_t v = 0; v < solver->nVars(); v++) {
        assert(solver->var_data[v].removed == Removed::none);
        if (seen[v] == 1) continue;
        //once definable, v joins the defining set for the variables after it
        if (definable_by_kitten(v, st) == l_True) {
            seen[v] = 1;
            ret.push_back(v);
        }
    }
    for(const uint32_t v: ret) seen[v] = 0;

    verb_print(1, "[irreg-gate-extend]"
               << " kitten ran: " << st.ran << " definable: " << st.definable
               << " too-many-occ: " << st.too_many_occ);

    solver->conf.max_occur_red_mb = backup;
    finish_up(orig_trail_sz);
    return ret;
}

// Returns new set that doesn't contain variables that are definable
vector<uint32_t> OccSimplifier::remove_definable_by_irreg_gate(const vector<uint32_t>& vars)
{
    assert(solver->okay());
    assert(solver->prop_at_head());

    vector<uint32_t> ret;
    auto orig_trail_size = solver->trail_size();

    startup = false;
    double backup = solver->conf.max_occur_red_mb;
    solver->conf.max_occur_red_mb = 0;
    if (!setup()) return vars;

    DefinableStats st;
    vector<uint32_t> vars2;
    for(const uint32_t& v: vars) {
        assert(solver->var_data[v].removed == Removed::none
            || solver->var_data[v].removed == Removed::replaced);
        const uint32_t v2 = solver->var_replacer->get_var_replaced_with(v);
        assert(solver->var_data[v2].removed == Removed::none);
        assert(v2 < seen.size());

        if (seen[v2]) continue;
        seen[v2] = 1;
        vars2.push_back(v2);
    }

    std::reverse(vars2.begin(), vars2.end());
    for(const auto& v: vars2) {
        assert(solver->var_data[v].removed == Removed::none);
        if (solver->value(v) != l_Undef) continue;
        //v is definable: drop it from the set the remaining ones may use
        if (definable_by_kitten(v, st) == l_True) seen[v] = 0;
        else ret.push_back(v);
    }
    for(const uint32_t v: vars2) seen[v] = 0;

    verb_print(1, "[gate-definable] no-cls-match-filt: " << st.no_cls_match
               << " kitten ran: " << st.ran << " definable: " << st.definable
               << " 0-occ: " << st.no_occ << " too-many-occ: " << st.too_many_occ);

    solver->conf.max_occur_red_mb = backup;
    finish_up(orig_trail_size);
    return ret;
}

void OccSimplifier::clean_sampl_get_empties(vector<uint32_t>& sampl_vars, vector<uint32_t>& empty_vars) {
    assert(solver->okay());
    assert(solver->prop_at_head());
    if (!setup()) return;

    auto orig_trail_size = solver->trail_size();
    startup = false;
    const double backup = solver->conf.max_occur_red_mb;
    solver->conf.max_occur_red_mb = 0;
    const double my_time = cpu_time();

    // Clean up sampl_vars from replaced and set variables
    map<uint32_t, uint32_t> sampl_var_pairs; //inter -> outer
    for(const uint32_t& v: sampl_vars) {
        uint32_t v2 = solver->var_replacer->get_var_replaced_with_outer(v);
        v2 = solver->map_outer_to_inter(v2);
        if (solver->value(v2) != l_Undef) continue;
        if (sampl_var_pairs.count(v2)) continue;
        assert(solver->var_data[v2].removed == Removed::none);
        sampl_var_pairs[v2] = v;
    }

    // Find empties
    uint32_t empty_occ = 0;
    sampl_vars.clear();
    if (!solver->okay()) goto end;

    for(auto& p: sampl_var_pairs) {
        const Lit l = Lit(p.first, false);
        uint32_t irred_and_red = solver->watches[l].size() + solver->watches[~l].size();
        if (solver->value(l) == l_Undef &&
                (irred_and_red == 0 || (solver->zero_irred_cls(l) && solver->zero_irred_cls(~l)))) {
            assert(p.first < solver->nVars());
            empty_occ++;
            empty_vars.push_back(p.second);
            verb_print(5, "[w-debug] empty_occ: " << p.second+1 << " int var: " << p.first+1);
            elim_var_by_str(l.var(), {});
        } else {
            sampl_vars.push_back(p.second);
        }
    }

    end:
    double time_used = cpu_time() - my_time;
    verb_print(1, "[empty] empty_occ: " << empty_occ << solver->conf.print_times(time_used));

    solver->conf.max_occur_red_mb = backup;
    finish_up(orig_trail_size);
}

vector<ITEGate> OccSimplifier::recover_ite_gates()
{
    vector<ITEGate> or_gates;
    auto orig_trail_size = solver->trail_size();

    startup = false;
    double backup = solver->conf.max_occur_red_mb;
    solver->conf.max_occur_red_mb = 0;
    if (!setup()) {
        delete gate_finder;
        gate_finder = nullptr;
        return or_gates;
    }

    vec<Watched> out_a_all;
    for(uint32_t i = 0; i < solver->nVars()*2; i++) {
        const Lit lit = Lit::toLit(i);
        out_a_all.clear();
        gates_poss.clear(); //temps, not needed
        gates_negs.clear(); //temps, not needed
        find_ite_gate(lit, solver->watches[lit], solver->watches[~lit],
                      gates_poss, gates_negs, //temporaries, actually not used
                      &out_a_all); // what we are looking for

        if (out_a_all.empty()) {
            continue;
        }

        //out_a_all contains N*2 clauses, every 2 make up an ITE
        //For each of 2:
        //     x -> (a=f)
        //    -x -> (a=g)
        // and we get back 2x 3-long clauses:
        // -a V  f V -x
        // -a V  g V  x
        // i.e. lhs[0] = f, lhs[2] = g, lhs[1] --> if TRUE selects lhs[2] otherwise lhs[1]
        for(uint32_t i2 = 0; i2 < out_a_all.size(); i2+=2) {
            ITEGate gate;
            gate.rhs = lit;
            seen[lit.var()] = 1;
            uint32_t at = 0;

            for(uint32_t x = 0; x < 2; x++) {
                Watched& w = out_a_all[i2+x];
                assert(w.is_clause());
                Clause* cl = solver->cl_alloc.ptr(w.get_offset());
                for(const auto&l : *cl) {
                    if (!seen[l.var()]) {
                        gate.lhs[at++] = l;
                        seen[l.var()] = 1;
                    }
                }
            }
            assert(at == 3);

            //Cleanup
            for(const auto& l: gate.get_all()) seen[l.var()] = 0;
            or_gates.push_back(gate);
        }
    }

    solver->conf.max_occur_red_mb = backup;
    finish_up(orig_trail_size);
    return or_gates;
}

struct OrGateSorterLHS {
    bool operator()(const OrGate& a, const OrGate& b)
    {
        if (a.lits.size() != b.lits.size()) return a.lits.size() < b.lits.size();
        for(uint32_t i = 0; i < a.lits.size(); i++) {
            if (a.lits[i] != b.lits[i]) return a.lits[i] < b.lits[i];
        }
        return a.rhs < b.rhs;
    }
};

struct GateLHSEq {
    bool operator()(const OrGate& a, const OrGate& b)
    {
        if (a.lits.size() != b.lits.size()) return false;
        for(uint32_t i = 0; i < a.lits.size(); i++) {
            if (a.lits[i] != b.lits[i]) return false;
        }
        return true;
    }
};

bool OccSimplifier::cl_rem_with_or_gates()
{
    assert(solver->okay());
    assert(solver->prop_at_head());
    assert(added_irred_bin.empty());
    assert(added_long_cl.empty());

    double my_time = cpu_time();
    gate_finder = new GateFinder(this, solver);
    gate_finder->find_all();
    auto gates = gate_finder->get_gates();
    gate_finder->cleanup();
    delete gate_finder;
    gate_finder = nullptr;
    limit_to_decrease = &gate_based_litrem_time_limit;

    uint64_t removed = 0;
    assert(to_clear.empty());

    for(auto const&g: gates) {
        if (g.lits.size() != 2) continue;

        solver->watches[~g.lits[0]].copyTo(poss);
        for(const auto& w: poss) {
            if (!w.is_clause()) continue;
            Clause* cl1 = solver->cl_alloc.ptr(w.get_offset());
            if (cl1->get_removed() || cl1->red()) continue;
            if (cl1->size() <= 3) continue; // we could mess with definition of gates
            if (cl1->stats.id == g.id) continue;

            [[maybe_unused]] bool found = false;
            for(auto const&l: *cl1) {
                if (l == ~g.lits[0]) {found = true; continue;}
                seen[l.toInt()] = 1;
                to_clear.push_back(l);
            }
            assert(found);

            solver->watches[~g.lits[1]].copyTo(negs);
            for(const auto& w2: negs) {
                if (!w2.is_clause()) continue;
                Clause* cl2 = solver->cl_alloc.ptr(w2.get_offset());
                if (cl1->get_removed()) continue; // COULD HAVE BEEN REMOVED BELOW
                if (cl2->get_removed() || cl2->red()) continue;
                if (cl2->stats.id == g.id) continue;
                if (cl2->size() != cl1->size()) continue;
                auto myabst1 = cl1->abst | abst_var(g.lits[1].var());
                auto myabst2 = cl2->abst | abst_var(g.lits[0].var());
                if (myabst1 != myabst2) continue;

                bool ok = true;
                found = false;
                for(auto const&l: *cl2) {
                    if (l == ~g.lits[1]) {found = true; continue;}
                    if (!seen[l.toInt()]) {ok = false; break;}
                }
                if (ok) {
                    assert(found);
                    dummy.clear();
                    for(auto const&l: *cl2) {
                        if (l == ~g.lits[1]) {dummy.push_back(~g.rhs); continue;}
                        dummy.push_back(l);
                    }

                    auto s = ClauseStats::combine_stats(cl1->stats, cl2->stats);
                    //RUP chain, in propagation order: cl1 and cl2 force
                    //~g.lits[0] and ~g.lits[1], then the gate's defining
                    //clause conflicts.
                    const vector<int32_t> hints =
                        {cl1->stats.id, cl2->stats.id, g.id};
                    full_add_clause(dummy, weaken_dummy, &s, false, &hints);
                    unlink_clause(w.get_offset(), true, false, true);
                    unlink_clause(w2.get_offset(), true, false, true);
                    removed++;
                    verb_print(2,"[cl-rem-gates] We could remove clauses: "
                        << *cl1 << " -- " << *cl2 << " based on gate: " << g);
                    if (!solver->okay()) {
                        for(auto const&l: to_clear) seen[l.toInt()] = 0;
                        to_clear.clear();
                        goto end;
                    }
                    break;
                }
            }
            for(auto const&l: to_clear) seen[l.toInt()] = 0;
            to_clear.clear();
        }
    }


    added_long_cl.clear();
    added_irred_bin.clear();

    end:
    solver->clean_occur_from_removed_clauses_only_smudged();
    free_clauses_to_free();

    SLOW_DEBUG_DO(check_n_occur());
    SLOW_DEBUG_DO(check_clauses_lits_ordered());

    //Update global stats
    const double time_used = cpu_time() - my_time;
    //const bool time_out = (*limit_to_decrease <= 0);
    verb_print(1, "[occ-cl-rem-gates] removed: " << removed << " T: " << cpu_time()-my_time);


    if (solver->sql_stats) {
        solver->sql_stats->time_passed_min(
            solver
            , "occ-cl-rem-gates"
            , time_used
        );
    }

    assert(solver->okay());
    assert(solver->prop_at_head());
    return solver->okay();
}

// Checks that both inputs l1 & l2 are in the Clause. If so, replaces it with the RHS
bool OccSimplifier::lit_rem_with_or_gates() {
    assert(solver->okay());
    assert(solver->prop_at_head());
    assert(added_irred_bin.empty());
    assert(added_long_cl.empty());

    double my_time = cpu_time();
    gate_finder = new GateFinder(this, solver);
    gate_finder->find_all();
    auto gates = gate_finder->get_gates();
    gate_finder->cleanup();
    delete gate_finder;
    gate_finder = nullptr;
    auto* old_limit_to_decrease = limit_to_decrease;
    limit_to_decrease = &gate_based_litrem_time_limit;

    // we can't have 2 definitions of the same gate with different RHS
    // Otherwise, we have a V b = c  --> i.e. a V b V -c exists
    //           and have a V b = d  --> i.e. a V b V -d exists
    //      and we could replace (a V b V -c) with d V -c
    //      and we could replace (a V b V -d) with c V -d
    //      which would loose the definiton of c->a V b and d-> a V b
    for(const auto& g: gates) assert(std::is_sorted(g.lits.begin(), g.lits.end()));
    std::sort(gates.begin(), gates.end(), OrGateSorterLHS());
    gates.erase(unique(gates.begin(), gates.end(), GateLHSEq()),gates.end());

    uint64_t shortened = 0;
    uint64_t removed = 0;
    //A gate whose definition is changed cannot be used: that may be thanks to another gate, whose definition
    //would then be changed thanks to this one, and both would be lost
    std::unordered_set<int32_t> changed;
    for(const auto& gate: gates) {
        if (!solver->okay()) goto end;
        if (solver->value(gate.rhs) != l_Undef) continue;
        if (changed.count(gate.id)) continue;
        for(auto const& l: gate.lits) seen[l.toInt()] = 1;

        Lit smallest = gate.lits[0];
        uint32_t smallest_val = solver->watches[gate.lits[0]].size();
        for(uint32_t i = 1; i < gate.lits.size(); i++) {
            const Lit l = gate.lits[i];
            const uint32_t sz = solver->watches[l].size();
            if (sz < smallest_val) {
                smallest = l;
                smallest_val = sz;
            }
        }
        solver->watches[smallest].copyTo(poss);

        for(const auto& w: poss) {
            if (!solver->okay()) break;
            if (w.is_bin() || w. is_bnn()) continue;
            assert(w.is_clause());
            const auto off = w.get_offset();
            Clause* cl = solver->cl_alloc.ptr(w.get_offset());
            if (cl->stats.id == gate.id || //the gate definition, skip
                cl->red() || //no need, slow
                cl->get_removed())
            {
                continue;
            }
            assert(!cl->freed());
            assert(cl->get_occur_linked());

            bool contains_rhs = false;
            bool contains_inv_rhs = false;
            uint32_t found = 0;
            for(auto const& l: *cl) {
                if (l == gate.rhs) contains_rhs = true;
                if (l == ~gate.rhs) contains_inv_rhs = true;
                if (seen[l.toInt()]) found++;
            }
            if (found < gate.lits.size()) continue;
            assert(found == gate.lits.size());

            changed.insert(cl->stats.id);
            if (contains_inv_rhs) {
                unlink_clause(off, true, false, true, {gate.id});
                removed++;
                continue;
            }
            shortened++;
            (*solver->frat) << deldelay << *cl << fin;
            const int32_t lrog_orig_id = cl->stats.id;
            //hints: the gate bins (rhs | ~l) for each gate lit, then orig
            solver->chain.clear();
            if (solver->frat->enabled()) {
                for(auto const& l: gate.lits) {
                    int32_t bid = 0;
                    for(const auto& wb: solver->watches[gate.rhs]) {
                        if (wb.is_bin() && wb.lit2() == ~l) { bid = wb.get_id(); break; }
                    }
                    assert(bid != 0 && "gate bin must exist");
                    solver->chain.push_back(bid);
                }
            }

            for(auto const& l: gate.lits) {
                solver->watches.smudge(l);
                remove_w_cl(solver->watches[l], off);
                n_occurs[l.toInt()]--;
                elim_calc_need_update.touch(l);
                removed_cl_with_var.touch(l);
                solver->mark_elim_cand(l);
                cl->strengthen(l);
            }

            solver->lit_stats.irred_lits-=gate.lits.size();
            if (!contains_rhs) {
                cl->enlarge_one();
                (*cl)[cl->size()-1] = gate.rhs;
                cl->recalc_abstraction();
                solver->watches[gate.rhs].push(Watched(off, cl->abst));
                n_occurs[gate.rhs.toInt()]++;
                elim_calc_need_update.touch(gate.rhs);
                solver->lit_stats.irred_lits++;
                std::sort(cl->begin(), cl->end());
            } else {
                cl->recalc_abstraction();
            }
            INC_ID(*cl);
            (*solver->frat) << add << *cl << fratchain << solver->chain << lrog_orig_id << fin;
            if (solver->frat->enabled()) {
                solver->frat->delayed_reason(cl->stats.id);
                solver->frat->delayed_reason(gate.id);
            }
            (*solver->frat) << findelay;
            if (!clean_clause(off, true)) {
                for(auto const& l: gate.lits) seen[l.toInt()] = 0;
                goto end;
            }
        }
        for(auto const& l: gate.lits) seen[l.toInt()] = 0;
    }

    added_long_cl.clear();
    added_irred_bin.clear();

    end:
    solver->clean_occur_from_removed_clauses_only_smudged();
    free_clauses_to_free();

    if (solver->okay()) {
        SLOW_DEBUG_DO(check_n_occur());
        SLOW_DEBUG_DO(check_clauses_lits_ordered());
    }

    const double time_used = cpu_time() - my_time;
    verb_print(1, "[occ-gate-based-lit-rem]"
        << " lit-rem: " << shortened
        << " cl-rem: " << removed
        << solver->conf.print_times(time_used, false));
    assert(limit_to_decrease == &gate_based_litrem_time_limit);
    limit_to_decrease = old_limit_to_decrease;

    if (solver->sql_stats)
        solver->sql_stats->time_passed_min( solver , "occ-gate-based-lit-rem" , time_used);

    return solver->okay();
}

bool OccSimplifier::execute_simplifier_strategy(const string& strategy)
{
    std::istringstream ss(strategy);
    std::string token;

    SLOW_DEBUG_DO(solver->check_no_removed_or_freed_cl_in_watch());
    while(std::getline(ss, token, ',')) {
        if (cpu_time() > solver->conf.max_time
            || solver->must_interrupt_asap()
            || solver->nVars() == 0
            || !solver->okay()
        ) {
            return solver->okay();
        }
        assert(added_long_cl.empty());
        assert(solver->prop_at_head());
        assert(solver->decision_level() == 0);
        assert(cl_to_free_later.empty());
        assert(solver->watches.get_smudged_list().empty());
        set_limits();

        #ifdef SLOW_DEBUG
        #if defined(STATS_NEEDED) || defined(FINAL_PREDICTOR)
        for (ClOffset offs: clauses) {
            Clause* cl = solver->cl_alloc.ptr(offs);
            if (cl->freed())
                continue;
            if (!cl->red()) {
                continue;
            }
            assert(solver->red_stats_extra[cl->stats.extra_pos].introduced_at_conflict != 0);
        }
        #endif
        solver->check_implicit_propagated();
        solver->check_all_nonxor_clause_propagated();
        solver->check_implicit_stats(true);
        solver->check_assumptions_sanity();
        check_no_marked_clauses();
        check_clauses_lits_ordered();
        #endif

        token = trim(token);
        std::transform(token.begin(), token.end(), token.begin(), ::tolower);
        if (!token.empty() && solver->conf.verbosity) {
            verb_print(1, "Executing OCC strategy token: " << COLYELLOWLIGHT << token << COLDEF);
            *solver->frat << __PRETTY_FUNCTION__ << " Executing OCC strategy token:" << token.c_str() << "\n";
        }

        std::optional<TimeScope> ts;
        if (!token.empty()) {
            solver->simp_stats_before(token);
            ts.emplace(solver->time_tally, token);
        }

        if (token == "occ-backw-sub-str") {
            backward_sub_str();
        } else if (token == "occ-backw-sub") {
            backward_sub();
        } else if (token == "occ-del-elimed") {
        } else if (token == "occ-ternary-res") {
            if (solver->conf.do_ternary) {
                ternary_res();
            }
        } else if (token == "occ-xor") {
#ifndef STATS_NEEDED
            CHECK_N_OCCUR_DO(check_n_occur());
            if (solver->conf.do_find_xors) {
                XorFinder finder(this, solver);
                finder.find_xors(); // beware can set UNSAT flag (ok = false)
                for(const auto& x: solver->xorclauses) for(const auto& v: x) xorclauses_vars[v] = 1;
                run_stats.xorTime += finder.get_stats().findTime;
            }
#endif
        } else if (token == "occ-lit-rem") {
            //TODO FRAT -- broken UNSAT actually!! :(
            if (!solver->frat->enabled()) all_occ_based_lit_rem();
        } else if (token == "occ-clean-implicit") {
            //BUG TODO
            //solver->clause_cleaner->clean_implicit_clauses();
        } else if (token == "occ-bve-empty") {
            if (solver->conf.do_empty_varelim) eliminate_empty_resolvent_vars();
        } else if (token == "occ-bve") {
            if (solver->conf.do_var_elim) {
                if (solver->conf.do_empty_varelim) eliminate_empty_resolvent_vars();
                if (solver->conf.do_full_varelim) if (!eliminate_vars()) continue;
                if (solver->conf.do_xor_varelim) eliminate_xor_vars();
            }
        } else if (token == "occ-rem-with-orgates") {
            lit_rem_with_or_gates();
        } else if (token == "occ-cl-rem-with-orgates") {
            cl_rem_with_or_gates();
        } else if (token == "occ-bva") {
            // nothing, ignore BVA
        } else if (token == "occ-resolv-subs") {
            subs_with_resolvent_clauses();
        } else if (token == "occ-sweep") {
            if (solver->conf.do_sweep) sweep();
        } else if (token.empty()) {
            //nothing, ignore empty token
        } else {
             cout << "ERROR: occur strategy '" << token << "' not recognised!" << endl;
            exit(-1);
        }
        if (!token.empty())
            solver->simp_stats_after(token);

        CHECK_N_OCCUR_DO(check_n_occur());
        SLOW_DEBUG_DO(check_cls_sanity());
        SLOW_DEBUG_DO(solver->check_no_removed_or_freed_cl_in_watch());
    }

    if (solver->okay()) assert(solver->prop_at_head());
    return solver->okay();
}

bool OccSimplifier::setup() {
    frat_func_start();
    assert(solver->okay());
    assert(solver->prop_at_head());
    assert(to_clear.empty());
    added_long_cl.clear();
    added_irred_bin.clear();
    added_cl_to_var.clear();
    n_occurs.clear();
    n_occurs.resize(solver->nVars()*2, 0);
    xorclauses_vars.clear();
    xorclauses_vars.resize(solver->nVars(), 0);
    DEBUG_ATTACH_MORE_DO(solver->check_all_clause_attached());
    DEBUG_ATTACH_MORE_DO(solver->check_all_clause_propagated());
    DEBUG_ATTACH_MORE_DO(solver->check_wrong_attach());

    //If too many clauses, don't do it
    if (solver->get_num_long_cls() > 40ULL*1000ULL*1000ULL*solver->conf.var_and_mem_out_mult
        || solver->lit_stats.irred_lits > 100ULL*1000ULL*1000ULL*solver->conf.var_and_mem_out_mult
    ) {
        verb_print(1, "[occ] will not link in occur, CNF has too many clauses/irred lits");
        return false;
    }

    if (!solver->clause_cleaner->remove_and_clean_all()) return false;
    solver->clear_gauss_matrices(false);
    for(auto& gw: solver->gwatches) gw.clear();
    for(const auto& x: solver->xorclauses) for(const auto& v: x) xorclauses_vars[v] = 1;

    //Setup
    clause_lits_added = 0;
    run_stats.clear();
    run_stats.num_calls++;
    clauses.clear();
    set_limits();
    limit_to_decrease = &strengthening_time_limit;
    if (!fill_occur_and_print_stats()) return false;
    set_limits(); // some limits depend on the number of clauses linked in, so we need
                  // to recalculate

    return solver->okay();
}

bool OccSimplifier::simplify(const bool _startup, const std::string& schedule) {
    if (!solver->bnns.empty()) return solver->okay();
    DEBUG_MARKED_CLAUSE_DO(assert(solver->no_marked_clauses()));

    assert(solver->gmatrices.empty());
    assert(solver->gqueuedata.empty());

    startup = _startup;
    if (!setup()) return solver->okay();

    const size_t origElimedSize = elimed_cls.size();
    const size_t orig_trail_size = solver->trail_size();

    sampling_vars_occsimp.clear();
    if (solver->conf.sampling_vars_set) {
        // sampling vars should not be eliminated
        assert(!solver->fast_backw.fast_backw_on);
        sampling_vars_occsimp.resize(solver->nVars(), false);
        for(uint32_t outer_var: solver->conf.sampling_vars) {
            outer_var = solver->var_replacer->get_var_replaced_with_outer(outer_var);
            uint32_t int_var = solver->map_outer_to_inter(outer_var);
            if (int_var < solver->nVars()) {
                sampling_vars_occsimp[int_var] = true;
            }
        }
    } else if (solver->fast_backw.fast_backw_on) {
        // fast backward arjun system
        sampling_vars_occsimp.resize(solver->nVars(), false);
        for(Lit p: *solver->fast_backw._assumptions) {
            uint32_t var = solver->fast_backw.indic_to_var->at(p.var());
            p = solver->var_replacer->get_lit_replaced_with_outer(p);
            p = solver->map_outer_to_inter(p);
            assert(solver->var_data[p.var()].removed == Removed::none);
            sampling_vars_occsimp[p.var()] = true;

            //Deal with indicators: var, var + orig_num_vars
            if (var == var_Undef) continue;
            uint32_t var2 = var + solver->fast_backw.orig_num_vars;
            var = solver->var_replacer->get_var_replaced_with_outer(var);
            var = solver->map_outer_to_inter(var);
            assert(solver->var_data[var].removed == Removed::none);
            if (sampling_vars_occsimp.size() > var) {
                sampling_vars_occsimp[var] = true;
            }

            var2 = solver->var_replacer->get_var_replaced_with_outer(var2);
            var2 = solver->map_outer_to_inter(var2);
            assert(solver->var_data[var2].removed == Removed::none);
            if (sampling_vars_occsimp.size() > var2) {
                sampling_vars_occsimp[var2] = true;
            }
        }

        //Deal with test_indic
        uint32_t v = *(solver->fast_backw.test_indic);
        if (v != var_Undef) {
            v = solver->var_replacer->get_var_replaced_with_outer(v);
            v = solver->map_outer_to_inter(v);
            if (sampling_vars_occsimp.size() > v) {
                sampling_vars_occsimp[v] = true;
            }
        }
    } else {
        sampling_vars_occsimp.shrink_to_fit();
    }

    last_trail_cleared = solver->getTrailSize();
    execute_simplifier_strategy(schedule);

    remove_by_frat_recently_elimed_clauses(origElimedSize);
    finish_up(orig_trail_size);

    return solver->okay();
}

bool OccSimplifier::ternary_res()
{
    assert(solver->okay());
    assert(cl_to_add_ternary.empty());
    assert(solver->prop_at_head());
    assert(cl_to_free_later.empty());
    assert(solver->watches.get_smudged_list().empty());
    SLOW_DEBUG_DO(solver->check_no_removed_or_freed_cl_in_watch());
    if (clauses.empty()) return solver->okay();

    double my_time = cpu_time();
    int64_t orig_ternary_res_time_limit = ternary_res_time_limit;
    auto* old_limit_to_decrease = limit_to_decrease;
    limit_to_decrease = &ternary_res_time_limit;
    Sub1Ret sub1_ret;

    //NOTE: the "clauses" here will change in size as we add resolvents
    size_t at = rnd_uint(solver->mtrand, clauses.size()-1);
    for(size_t i = 0; i < clauses.size(); i++) {
        ClOffset offs = clauses[(at+i) % clauses.size()];
        Clause * cl = solver->cl_alloc.ptr(offs);
        *limit_to_decrease -= 10;
        if (!cl->freed()
            && !cl->get_removed()
            && !cl->is_ternary_resolved
            && cl->size() == 3
            && !cl->red()
            && *limit_to_decrease > 0
            && ternary_res_cls_limit > 0
        ) {
            if (!perform_ternary(cl, offs, sub1_ret)) goto end;
        }
    }

    if (!sub_str_with_added_long_and_bin(false)) goto end;
    assert(added_long_cl.empty());

    end:
    //Update global stats
    const double time_used = cpu_time() - my_time;
    const bool time_out = (*limit_to_decrease <= 0);
    const double time_remain =  float_div(*limit_to_decrease, orig_ternary_res_time_limit);
    verb_print(1, "[occ-ternary-res] Ternary"
    << " res-tri: " << run_stats.ternary_added_tri
    << " res-bin: " << run_stats.ternary_added_bin
    << " sub: " << sub1_ret.sub
    << " str: " << sub1_ret.str
    << solver->conf.print_times(time_used, time_out, time_remain));
    if (solver->sql_stats) {
        solver->sql_stats->time_passed(
            solver
            , "ternary res"
            , time_used
            , time_out
            , time_remain
        );
    }
    run_stats.triresolveTime += time_used;
    solver->clean_occur_from_removed_clauses_only_smudged();
    free_clauses_to_free();
    limit_to_decrease = old_limit_to_decrease;

    return solver->okay();
}

bool OccSimplifier::perform_ternary(Clause* cl, ClOffset offs, Sub1Ret& sub1_ret)
{
    assert(cl->size() == 3);
    assert(!cl->red());
    assert(solver->okay());

    cl->is_ternary_resolved = 1;
    *limit_to_decrease -= 3;
    for(const Lit l: *cl) seen[l.toInt()] = 1;

    size_t largest = 0;
    Lit dont_check = lit_Undef;
    for(const Lit l: *cl) {
        size_t sz = n_occurs[l.toInt()] + n_occurs[(~l).toInt()];
        if (sz > largest) {
            largest = sz;
            dont_check = l;
        }
    }

    assert(cl_to_add_ternary.empty());
    for(const Lit l: *cl) {
        if (l == dont_check) continue;
        check_ternary_cl(cl, offs, solver->watches[l]);
        check_ternary_cl(cl, offs, solver->watches[~l]);
    }

    //clean up
    for(const Lit l: *cl) seen[l.toInt()] = 0;

    //Add new ternary resolvents
    for(const Tri& newcl: cl_to_add_ternary) {
        ClauseStats stats;
        #if defined(STATS_NEEDED) || defined (FINAL_PREDICTOR)
        stats.last_touched_any = solver->sum_conflicts;
        #endif
        stats.is_ternary_resolvent = true;
        #if defined(STATS_NEEDED) || defined(FINAL_PREDICTOR)
        ClauseStatsExtra stats_extra;
        stats_extra.introduced_at_conflict = solver->sum_conflicts;
        stats_extra.orig_size = 3;
        #endif

        stats.which_red_array = 0;

        #ifdef STATS_NEEDED
        const bool to_track = (double)rnd_uint(solver->mtrand,100000)/100000.0
            < solver->conf.dump_individual_cldata_ratio;
        #endif

        tmp_tern_res.assign(newcl.lits.begin(), newcl.lits.begin() + newcl.size);

        const vector<int32_t> hints = {newcl.parents.first, newcl.parents.second};
        Clause* new_cl = full_add_clause(tmp_tern_res, finalLits_ternary, &stats, true, &hints);
        if (new_cl) {
            #ifdef STATS_NEEDED
            new_cl->stats.is_tracked = to_track;
            if (to_track) {
                stats_extra.orig_ID = new_cl->stats.id;
                if (solver->sql_stats) solver->sql_stats->update_id(new_cl->stats.id, new_cl->stats.id);
            }
            new_cl->stats.locked_for_data_gen = to_track &&
                (double)rnd_uint(solver->mtrand,100000)/100000.0  < solver->conf.lock_for_data_gen_ratio;
            #endif
            #if defined(STATS_NEEDED) || defined(FINAL_PREDICTOR)
            solver->red_stats_extra.push_back(stats_extra);
            new_cl->stats.extra_pos = solver->red_stats_extra.size()-1;
            #endif
            tern_res_offs.push_back(solver->cl_alloc.get_offset(new_cl));
        } else {
            if (!solver->okay()) return false;
        }
        *limit_to_decrease-=20;
        ternary_res_cls_limit--;
    }
    cl_to_add_ternary.clear();

    //sub-str only after ALL adds: it can delete a parent of a queued resolvent
    for(const ClOffset off: tern_res_offs) {
        const Clause* c = solver->cl_alloc.ptr(off);
        if (c->freed() || c->get_removed()) continue;
        if (!sub_str->backw_sub_str_with_long(off, sub1_ret)) {
            tern_res_offs.clear();
            return false;
        }
    }
    tern_res_offs.clear();

    return solver->okay();
}

void OccSimplifier::check_ternary_cl(Clause* cl, ClOffset offs, watch_subarray ws)
{
    *limit_to_decrease -= ws.size()*2;
    for (const Watched& w: ws) {
        if (!w.is_clause() || w.get_offset() == offs)
            continue;

        ClOffset offs2 = w.get_offset();
        Clause * cl2 = solver->cl_alloc.ptr(offs2);
        *limit_to_decrease -= 10;
        if (!cl2->freed()
            && !cl2->get_removed()
            && cl2->size() == 3
            && !cl2->red()
        ) {
            uint32_t num_lits = 0;
            uint32_t num_vars = 0;
            Lit lit_clash = lit_Undef;
            for(Lit l2: *cl2) {
                num_vars += (seen[l2.toInt()] || seen[(~l2).toInt()]);
                num_lits += seen[l2.toInt()];
                if (seen[(~l2).toInt()]) {
                    lit_clash = l2;

                    //It's symmetric so only do it one way
                    // I can resolve
                    //      "a b c" with "a -b d" OR
                    //      "a -b d" with "a b c"
                    // This ensures we only do it one way.
                    if (!lit_clash.sign()) {
                        lit_clash = lit_Error;
                        break;
                    }
                }
            }

            //Not tri resolveeable or the wrong side of the symmetry
            if (lit_clash == lit_Error) {
                continue;
            }

            //Becomes tri
            if ((num_vars == 2 && num_lits == 1) ||
                (solver->conf.allow_ternary_bin_create &&
                    num_vars == 3 && num_lits == 2)
            ) {
                *limit_to_decrease-=20;

                Tri newcl;
                newcl.parents = {cl->stats.id, cl2->stats.id};
                for(Lit l: *cl) {
                    if (l.var() != lit_clash.var())
                        newcl.lits[newcl.size++] = l;
                }
                for(Lit l: *cl2) {
                    if (l.var() != lit_clash.var()
                        && !seen[l.toInt()]
                    ) {
                        newcl.lits[newcl.size++] = l;
                    }
                }

                assert(newcl.size < 4 && newcl.size > 1);
                if (newcl.size == 2 || newcl.size == 3) {
                    if (newcl.size == 2) {
                        run_stats.ternary_added_bin++;
                    } else {
                        assert(newcl.size == 3);
                        run_stats.ternary_added_tri++;
                    }
                    cl_to_add_ternary.push_back(newcl);
                }
            }
        }
    }
}

void OccSimplifier::fill_tocheck_seen(const vec<Watched>& ws, vector<uint32_t>& tocheck)
{
    for(const auto& w: ws) {
        assert(!w.is_bnn());
        if (w.is_bin()) {
            if (w.red()) continue;
            const uint32_t v = w.lit2().var();
            if (!seen[v]) {
                tocheck.push_back(v);
                seen[v] = 1;
            }
        } else if (w.is_clause()) {
            const Clause& cl2 = *solver->cl_alloc.ptr(w.get_offset());
            if (cl2.get_removed() || cl2.red()) continue;
            for(auto const& l: cl2) {
                if (!seen[l.var()]) {
                    tocheck.push_back(l.var());
                    seen[l.var()] = 1;
                }
            }
        }
    }
}

void OccSimplifier::backward_sub()
{
    auto backup = subsumption_time_limit;
    subsumption_time_limit = 0;
    auto* old_limit_to_decrease = limit_to_decrease;
    limit_to_decrease = &subsumption_time_limit;
    assert(cl_to_free_later.empty());

    subsumption_time_limit += (int64_t)
        ((double)backup*solver->conf.subsumption_time_limit_ratio_sub_str_w_bin);

    assert(cl_to_free_later.empty());
    assert(solver->watches.get_smudged_list().empty());

    subsumption_time_limit += (int64_t)
        ((double)backup*solver->conf.subsumption_time_limit_ratio_sub_w_long);
    sub_str->backw_sub_long_with_long();

    solver->clean_occur_from_removed_clauses_only_smudged();
    free_clauses_to_free();
    limit_to_decrease = old_limit_to_decrease;
}

bool OccSimplifier::backward_sub_str()
{
    assert(cl_to_free_later.empty());
    assert(solver->watches.get_smudged_list().empty());

    auto backup = subsumption_time_limit;
    subsumption_time_limit = 0;
    auto* old_limit_to_decrease = limit_to_decrease;
    limit_to_decrease = &subsumption_time_limit;

    auto cleanup = [&]() {
        solver->clean_occur_from_removed_clauses_only_smudged();
        free_clauses_to_free();
        limit_to_decrease = old_limit_to_decrease;
    };

    //Sub-str long with bins
    subsumption_time_limit += (int64_t)
        ((double)backup*solver->conf.subsumption_time_limit_ratio_sub_str_w_bin);
    if (!sub_str->backw_sub_str_long_with_bins()
        || solver->must_interrupt_asap()
    ) {
        cleanup();
        return solver->okay();
    }

    //Sub long with long
    subsumption_time_limit += (int64_t)
        ((double)backup*solver->conf.subsumption_time_limit_ratio_sub_w_long);
    sub_str->backw_sub_long_with_long();
    if (solver->must_interrupt_asap()) {
        cleanup();
        return solver->okay();
    }

    //Sub+Str long with long
    limit_to_decrease = &strengthening_time_limit;
    if (!sub_str->backw_sub_str_long_with_long()
        || solver->must_interrupt_asap()
    ) {
        cleanup();
        return solver->okay();
    }

    //Deal with added long and bin
    if (!sub_str_with_added_long_and_bin(true)
        || solver->must_interrupt_asap()
    ) {
        cleanup();
        return solver->okay();
    }

    cleanup();
    return solver->okay();
}

bool OccSimplifier::fill_occur() {
    //Calculate binary clauses' contribution to n_occurs
    for (size_t ws_lit = 0; ws_lit < solver->watches.size(); ws_lit++) {
        const Lit lit = Lit::toLit(ws_lit);
        watch_subarray_const ws = solver->watches[lit];
        for (const auto& w: ws) {
            if (w.is_bin() && !w.red() && lit < w.lit2()) {
                n_occurs[lit.toInt()]++;
                n_occurs[w.lit2().toInt()]++;
            }
        }
    }

    //Add irredundant to occur
    uint64_t mem_usage = calc_mem_usage_of_occur(solver->long_irred_cls);
    print_mem_usage_of_occur(mem_usage);
    if (mem_usage > solver->conf.max_occur_irred_mb*1000ULL*1000ULL*solver->conf.var_and_mem_out_mult) {
        verb_print(1, "[occ] Memory usage of occur is too high, unlinking and skipping occur");
        CompleteDetachReatacher detRet(solver);
        detRet.reattachLongs(true);
        return false;
    }

    link_in_data_irred = link_in_clauses(
        solver->long_irred_cls
        , true //add to occur list
        , numeric_limits<uint32_t>::max()
        , numeric_limits<int64_t>::max()
    );
    solver->long_irred_cls.clear();
    verb_print(1, "[occ] Linked in IRRED BIN by default: " << solver->bin_tri.irred_bins);
    verb_print(1, "[occ] Linked in RED   BIN by default: " << solver->bin_tri.red_bins);
    print_linkin_data(link_in_data_irred);

    //Add redundant to occur. Only the likely-kept ones: linking in the
    //whole DB makes every occ-based pass go over it all
    if (solver->conf.max_red_link_in_size > 0) {
        vector<ClOffset> occ_link;
        vector<ClOffset> rest;
        for(const ClOffset offs: solver->long_red_cls[0]) {
            const Clause* cl = solver->cl_alloc.ptr(offs);
            if (solver->reduceDB->likely_to_be_kept(*cl)) occ_link.push_back(offs);
            else rest.push_back(offs);
        }

        mem_usage = calc_mem_usage_of_occur(occ_link);
        print_mem_usage_of_occur(mem_usage);
        bool linkin = true;
        if (mem_usage > solver->conf.max_occur_red_mb*1000ULL*1000ULL*solver->conf.var_and_mem_out_mult) {
            linkin = false;
        }
        //Sort, so we get the shortest ones in at least
        std::sort(occ_link.begin(), occ_link.end(), ClauseSizeSorter(solver->cl_alloc));

        link_in_data_red = link_in_clauses(
            occ_link
            , linkin
            , solver->conf.max_red_link_in_size
            , solver->conf.max_occur_red_lit_linked_m*1000ULL*1000ULL*solver->conf.var_and_mem_out_mult
        );
        solver->long_red_cls[0] = rest;
    }

    //Don't really link in the rest
    for(auto& lredcls: solver->long_red_cls) {
        link_in_clauses(lredcls, false, 0, 0);
    }
    for(auto& lredcls: solver->long_red_cls) {
        lredcls.clear();
    }

    LinkInData combined = link_in_data_irred;
    combined += link_in_data_red;
    print_linkin_data(combined);

    return true;
}

// This must NEVER be called during solve. Only JUST BEFORE Solver::solve() is called
//   otherwise, uneliminated_vars_since_last_solve<T> will be wrong
// Takes INTERNAL var
bool OccSimplifier::uneliminate(uint32_t var)
{
    assert(solver->decision_level() == 0);
    assert(solver->okay());

    //Check that it was really eliminated
    assert(solver->var_data[var].removed == Removed::elimed);
    assert(solver->value(var) == l_Undef);

    build_elimed_map();

    //Uneliminate it in theory
    bvestats_global.num_vars_elimed--;
    solver->var_data[var].removed = Removed::none;
    solver->mark_elim_cand(var);
    solver->set_decision_var(var);

    //Find if variable is really needed to be eliminated
    var = solver->map_inter_to_outer(var);
    uint32_t at_elimed_cls = blk_var_to_cls[var];
    if (at_elimed_cls == numeric_limits<uint32_t>::max()) return solver->okay();

    //Eliminate it in practice
    //NOTE: Need to eliminate in theory first to avoid infinite loops

    //Mark for removal from elimed list
    const bool is_xor = elimed_cls[at_elimed_cls].is_xor;
    elimed_cls[at_elimed_cls].toRemove = true;
    can_remove_elimed_clauses = true;
    assert(elimed_cls[at_elimed_cls].at(0, elimed_cls_lits).var() == var);

    //Re-insert into Solver

    vector<Lit> lits;
    size_t bat = 1; // 0th is marker
    while(bat < elimed_cls[at_elimed_cls].size()) {
        Lit l = elimed_cls[at_elimed_cls].at(bat, elimed_cls_lits);
        if (l == lit_Undef) {
            if (is_xor) solver->add_xor_clause_outside(lits, true);
            else solver->add_clause_outside(lits, false, true);
            if (!solver->okay()) return false;
            lits.clear();
        } else {
            lits.push_back(l);
        }
        bat++;
    }

    return solver->okay();
}

void OccSimplifier::remove_by_frat_recently_elimed_clauses(size_t origElimedSize)
{
    if (!solver->frat->enabled()) {
        newly_elimed_cls_IDs.clear();
        return;
    }

    verb_print(6, "Deleting elimed clauses for FRAT$");
    uint32_t at_ID = 0;
    vector<Lit> lits;
    for(size_t i = origElimedSize; i < elimed_cls.size(); i++) {
        lits.clear();
        size_t at = 1;
        while(at < elimed_cls[i].size()) {
            const Lit l = elimed_cls[i].at(at, elimed_cls_lits);
            if (l == lit_Undef) {
                const int32_t id = newly_elimed_cls_IDs[at_ID++];
                if (id == 0) {} //weaken_with_resolvents() did it
                else if (elimed_cls[i].is_xor) *solver->frat << delx << id << lits << fin;
                else *solver->frat << weakencl << id << lits << fin;
                lits.clear();
            } else {
                lits.push_back(solver->map_outer_to_inter(l));
            }
            at++;
        }
    }
    newly_elimed_cls_IDs.clear();
}

void OccSimplifier::build_elimed_map() {
    if (elimed_map_built) return;

    clean_elimed_cls();
    blk_var_to_cls.clear();
    blk_var_to_cls.resize(solver->nVarsOuter(), numeric_limits<uint32_t>::max());
    for(size_t i = 0; i < elimed_cls.size(); i++) {
        const ElimedClauses& elimed = elimed_cls[i];
        uint32_t elimedon = elimed.at(0, elimed_cls_lits).var();
        assert(elimedon < blk_var_to_cls.size());
        blk_var_to_cls[elimedon] = i;
    }
    elimed_map_built = true;
}

void OccSimplifier::finish_up(size_t orig_trail_size) {
    run_stats.zeroDepthAssings = solver->trail_size() - orig_trail_size;
    const double my_time = cpu_time();
    frat_func_start();

    //Add back clauses to solver
    solver->simp_stats_before("occ-finishup");
    remove_all_longs_from_watches();
    if (solver->okay()) {
        assert(solver->prop_at_head());
        add_back_to_solver();
        if (solver->okay()) solver->ok = solver->propagate<true>().isnullptr();
        if (solver->okay()) solver->attach_xorclauses();
        SLOW_DEBUG_DO(if (solver->okay()) solver->check_wrong_attach());
    } else {
        for(const auto& offs: clauses) {
            Clause* cl = solver->cl_alloc.ptr(offs);
            if (cl->get_removed() || cl->freed()) continue;
            *solver->frat << del << *cl << fin;
            solver->free_cl(cl);
        }
    }

    //Update global stats
    const double time_used = cpu_time() - my_time;
    run_stats.finalCleanupTime += time_used;
    if (solver->sql_stats) {
        solver->sql_stats->time_passed_min(
            solver
            , "occur cleanup"
            , time_used
        );
    }
    global_stats += run_stats;
    sub_str->finishedRun();

    //Sanity checks
    if (solver->okay()) {
        #ifdef SLOW_DEBUG
        solver->check_all_clause_attached();
        solver->check_wrong_attach();
        solver->check_stats();
        solver->check_implicit_propagated();
        solver->check_all_nonxor_clause_propagated();
        #endif
    }

    if (solver->ok) check_elimed_vars_are_unassignedAndStats();

    //Let's just clean up ourselves a bit. clauses.clear() must run before
    //the occ-finishup AFTER line: add_back_to_solver() leaves the same
    //offsets in both OccSimplifier::clauses and solver->long_irred_cls, so
    //get_num_long_irred_cls() would double-count until we drop the former.
    clauses.clear();
    solver->simp_stats_after("occ-finishup");
    frat_func_end();
}

void OccSimplifier::sanityCheckElimedVars() const {
    //First, sanity-check the long clauses
    for (const auto& off : clauses) {
        const Clause* cl = solver->cl_alloc.ptr(off);
        if (cl->freed()) continue;
        for (const Lit lit: *cl) {
            if (solver->var_data[lit.var()].removed == Removed::elimed) {
                cout
                << "Error: elimed var -- Lit " << lit << " in clause"
                << endl
                << "wrongly left in clause: " << *cl
                << endl;
                std::exit(-1);
            }
        }
    }

    //Then, sanity-check the binary clauses
    for (size_t ws_lit = 0; ws_lit < solver->watches.size(); ws_lit++) {
        const Lit lit = Lit::toLit(ws_lit);
        watch_subarray_const ws = solver->watches[lit];
        for (const auto& w : ws) {
            if (w.is_bin()) {
                if (solver->var_data[lit.var()].removed == Removed::elimed
                        || solver->var_data[w.lit2().var()].removed == Removed::elimed
                ) {
                    cout
                    << "Error: A var is elimed in a binary clause: "
                    << lit << " , " << w.lit2()
                    << endl;
                    std::exit(-1);
                }
            }
        }
    }
}

void OccSimplifier::set_limits()
{
    subsumption_time_limit     = 450LL*1000LL*solver->conf.subsumption_time_limitM
        *solver->conf.global_timeout_multiplier;
    strengthening_time_limit   = 200LL*1000LL*solver->conf.strengthening_time_limitM
        *solver->conf.global_timeout_multiplier;
    gate_based_litrem_time_limit = strengthening_time_limit;
    norm_varelim_time_limit    = 4ULL*1000LL*1000LL*solver->conf.varelim_time_limitM
        *solver->conf.global_timeout_multiplier;
    resolvent_sub_time_limit    = 500LL*1000LL*solver->conf.varelim_time_limitM
        *solver->conf.global_timeout_multiplier;
    xor_varelim_time_limit    = 1000LL*1000LL*solver->conf.varelim_time_limitM
        *solver->conf.global_timeout_multiplier;
    empty_varelim_time_limit   = 200LL*1000LL*solver->conf.empty_varelim_time_limitM
        *solver->conf.global_timeout_multiplier;
    varelim_sub_str_limit      = 1000ULL*1000ULL*solver->conf.varelim_sub_str_limitM
        *solver->conf.global_timeout_multiplier;
    ternary_res_time_limit     = 1000ULL*1000ULL*solver->conf.ternary_res_time_limitM
        *solver->conf.global_timeout_multiplier;
    occ_based_lit_rem_time_limit = 1000ULL*1000ULL*solver->conf.occ_based_lit_rem_time_limitM
        *solver->conf.global_timeout_multiplier;
    ternary_res_cls_limit = link_in_data_irred.cl_linked * solver->conf.ternary_max_create;
    weaken_time_limit = 1000ULL*1000ULL*solver->conf.weaken_time_limitM
        *solver->conf.global_timeout_multiplier;
    sweep_time_limit = 1000LL*1000LL*solver->conf.sweep_time_limitM
        *solver->conf.global_timeout_multiplier;

    //If variable elimination isn't going so well
    if (bvestats_global.testedToElimVars > 0
        && float_div(bvestats_global.num_vars_elimed, bvestats_global.testedToElimVars) < 0.1
    ) {
        norm_varelim_time_limit /= 2;
    }

    #ifdef BIT_MORE_VERBOSITY
    cout << solver->conf.prefix << "clause_lits_added: " << clause_lits_added << endl;
    #endif

    norm_varelim_time_limit *= 4;
    empty_varelim_time_limit *= 4;
    subsumption_time_limit *= 2;
    strengthening_time_limit *= 2;
    varelim_sub_str_limit *= 10;

    varelim_num_limit = ((double)solver->get_num_free_vars() * solver->conf.var_elim_ratio_per_iter);
    varelim_linkin_limit_bytes = solver->conf.var_linkin_limit_MB *1000LL*1000LL*solver->conf.var_and_mem_out_mult;

    if (!solver->conf.do_strengthen_with_occur) {
        strengthening_time_limit = 0;
    }
}

void OccSimplifier::clean_elimed_cls()
{
    assert(solver->decision_level() == 0);
    auto i = elimed_cls.begin();
    auto j = elimed_cls.begin();

    uint64_t i_lits = 0;
    uint64_t j_lits = 0;
    for (auto end = elimed_cls.end(); i != end; ++i) {
        const uint32_t elimed_on = solver->map_outer_to_inter(i->at(0, elimed_cls_lits).var());
        if (solver->var_data[elimed_on].removed == Removed::elimed
            && solver->value(elimed_on) != l_Undef
        ) {
            cerr << "ERROR: var " << Lit(elimed_on, false) << " elimed,"
            << " value: " << solver->value(elimed_on) << endl;
            assert(false); exit(-1);
        }

        if (i->toRemove) {
            elimed_map_built = false;
            i_lits += i->size();
            assert(i_lits == i->end);
            i->start = numeric_limits<uint64_t>::max();
            i->end = numeric_limits<uint64_t>::max();
        } else {
            assert(solver->var_data[elimed_on].removed == Removed::elimed);

            //beware we might change this
            const size_t sz = i->size();

            //don't copy if we don't need to
            if (!elimed_map_built) {
                for(size_t x = 0; x < sz; x++) {
                    elimed_cls_lits[j_lits++] = elimed_cls_lits[i_lits++];
                }
            } else {
                i_lits += sz;
                j_lits += sz;
            }
            assert(i_lits == i->end);
            i->start = j_lits-sz;
            i->end   = j_lits;
            *j++ = *i;
        }
    }
    elimed_cls_lits.resize(j_lits);
    elimed_cls.resize(elimed_cls.size()-(i-j));
    can_remove_elimed_clauses = false;
}

void OccSimplifier::rem_cls_from_watch_due_to_varelim(const Lit lit, bool only_set_is_removed) {
    elimed_map_built = false;

    //Copy&clear i.e. MOVE
    solver->watches[lit].moveTo(tmp_rem_cls_copy);
    assert(solver->watches[lit].empty());

    vector<Lit>& lits = tmp_rem_lits;
    for (const Watched watch :tmp_rem_cls_copy) {
        lits.clear();
        bool red = false;

        if (watch.is_clause()) {
            const ClOffset offset = watch.get_offset();
            const Clause& cl = *solver->cl_alloc.ptr(offset);
            if (cl.get_removed()) continue;
            assert(!cl.freed());

            //Put clause into elimed status
            if (!cl.red()) {
                bvestats.clauses_elimed_long++;
                bvestats.clauses_elimed_sumsize += cl.size();

                lits.resize(cl.size());
                std::copy(cl.begin(), cl.end(), lits.begin());
                add_clause_to_blck(lits, cl.stats.id);
            } else {
                red = true;
            }

            //Remove -- only FRAT the ones that are redundant
            //The irred will be removed thanks to 'elimed' system
            unlink_clause(offset, cl.red(), true, only_set_is_removed);
        } else if (watch.is_bin()) {
            //Update stats
            if (!watch.red()) {
                bvestats.clauses_elimed_bin++;
                bvestats.clauses_elimed_sumsize += 2;
            } else {
                red = true;
            }

            //Put clause into elimed status
            lits.resize(2);
            lits[0] = lit;
            lits[1] = watch.lit2();
            if (!watch.red()) {
                add_clause_to_blck(lits, watch.get_id());
                n_occurs[lits[0].toInt()]--;
                n_occurs[lits[1].toInt()]--;
                removed_cl_with_var.touch(lits[0]);
                removed_cl_with_var.touch(lits[1]);
                solver->mark_elim_cand(lits[0]);
                solver->mark_elim_cand(lits[1]);
                elim_calc_need_update.touch(lits[0]);
                elim_calc_need_update.touch(lits[1]);
            } else {
                //If redundant, delayed elimed-based FRAT deletion will not work
                //so delete explicitly
                (*solver->frat) << del << redcl << watch.get_id() << lits[0] << lits[1] << fin;
            }

            //Remove
            //*limit_to_decrease -= (long)solver->watches[lits[0]].size()/4; //This is zero
            *limit_to_decrease -= (long)solver->watches[lits[1]].size()/4;
            solver->detach_bin_clause(lits[0], lits[1], red, watch.get_id(), true, true);
        } else {
            // IDX for XOR elimination
        }
    }
}

void OccSimplifier::add_clause_to_blck(const vector<Lit>& lits, const int32_t id) {
    for(const Lit& l: lits) {
        removed_cl_with_var.touch(l.var());
        solver->mark_elim_cand(l);
        elim_calc_need_update.touch(l.var());
    }

    vector<Lit> lits_outer = lits;
    solver->map_inter_to_outer(lits_outer);
    for(Lit l: lits_outer) elimed_cls_lits.push_back(l);
    elimed_cls_lits.push_back(lit_Undef);
    elimed_cls.back().end = elimed_cls_lits.size();
    newly_elimed_cls_IDs.push_back(id);
}

///Load one side's clauses into kitten with the pivot stripped. Kitten clause
///ids index kit_id_to_watch, so cores map straight back to CMS clauses.
void OccSimplifier::add_kitten_cls(const vec<Watched>& ws, const Lit elim_lit)
{
    for(const auto& w: ws) {
        kit_cl_tmp.clear();
        if (w.is_clause()) {
            Clause& cl = *solver->cl_alloc.ptr(w.get_offset());
            assert(!cl.get_removed());
            assert(!cl.red());
            for(const auto& l: cl) {
                if (l.var() != elim_lit.var()) kit_cl_tmp.push_back(l.toInt());
            }
        } else if (w.is_bin()) {
            assert(!w.red());
            kit_cl_tmp.push_back(w.lit2().toInt());
        } else {
            assert(false);
            continue;
        }
        bvestats.kitlits_added += kit_cl_tmp.size();
        kitten_clause_with_id_and_exception(
            kit, kit_id_to_watch.size(), kit_cl_tmp.size(), kit_cl_tmp.data(),
            std::numeric_limits<unsigned>::max());
        kit_id_to_watch.push_back(w);
    }
}

extern "C" {
static void occ_gate_core_id_cb(void* state, unsigned id)
{
    ((CMSat::OccSimplifier*)state)->gate_core_id_cb(id);
}

static void occ_gate_trace_cb(
    void* state, unsigned cid, unsigned id, bool learned,
    size_t sz, const unsigned* lits, size_t chsz, const unsigned* chain)
{
    ((CMSat::OccSimplifier*)state)->gate_trace_cb(cid, id, learned, sz, lits, chsz, chain);
}
}

void OccSimplifier::gate_core_id_cb(unsigned id)
{
    assert(id < kit_core_marks.size());
    kit_core_marks[id] = 1;
}

void OccSimplifier::gate_trace_cb(
    unsigned cid, unsigned id, bool learned,
    size_t sz, const unsigned* lits, size_t chsz, const unsigned* chain)
{
    kit_trace.emplace_back();
    KitTraceCl& c = kit_trace.back();
    c.kid = cid;
    c.learned = learned;
    if (!learned) {
        assert(!chsz);
        c.orig_id = id;
    } else {
        for (size_t i = 0; i < sz; i++) c.lits.push_back(Lit::toLit(lits[i]));
        //kitten hands the chain in reverse resolution order
        for (const unsigned* p = chain + chsz; p != chain; p--)
            c.chain.push_back(*(p-1));
    }
}

///Kitten's core came from one polarity only, so `{C \ {unit_lit} : C in
///occs(unit_lit)}` is UNSAT and `unit_lit` is implied -- CaDiCaL's
///`definition_unit`. That unit is not RUP, so replay kitten's core trace as
///FRAT lemmas: each learned core lemma becomes the same clause plus
///`unit_lit`, and the trace's empty clause becomes the unit. Fills
///gate_lemmas, last entry being the unit.
bool OccSimplifier::build_core_unit_chain(const Lit unit_lit)
{
    gate_lemmas.clear();
    if (!solver->frat->enabled()) {
        gate_lemmas.resize(1);
        gate_lemmas[0].lits.push_back(unit_lit);
        return true;
    }

    kit_trace.clear();
    kitten_trace_core(kit, this, occ_gate_trace_cb);
    if (kit_trace.empty() || !kit_trace.back().learned
        || !kit_trace.back().lits.empty()) return false;

    std::unordered_map<unsigned, int32_t> kid_to_id;
    for(const auto& c: kit_trace) {
        if (!c.learned) {
            //an original clause: the CMS clause we exported, pivot included
            assert(c.orig_id < kit_id_to_watch.size());
            kid_to_id[c.kid] = watch_cl_id(kit_id_to_watch[c.orig_id]);
            continue;
        }

        gate_lemmas.resize(gate_lemmas.size()+1);
        GateLemma& lem = gate_lemmas.back();
        lem.lits = c.lits;
        lem.lits.push_back(unit_lit);
        for(const unsigned ki: c.chain) {
            const auto it = kid_to_id.find(ki);
            if (it == kid_to_id.end()) return false;
            lem.hints.push_back(it->second);
        }
        //the empty clause is the unit, add_clause_int gives it its ID
        if (!c.lits.empty()) {
            lem.id = ++solver->clause_id;
            kid_to_id[c.kid] = lem.id;
        }
    }

    return !gate_lemmas.empty() && gate_lemmas.back().id == 0;
}

bool OccSimplifier::find_irreg_gate(
    Lit elim_lit
    , watch_subarray_const a
    , watch_subarray_const b
    , vec<Watched>& out_a
    , vec<Watched>& out_b
) {
    bvestats.irreg_gate_entered++;
    // Too expensive
    if (bvestats.turned_off_irreg_gate ||
            bvestats.kitlits_added > (double)solver->conf.global_timeout_multiplier * (double)solver->conf.picosat_gate_limitK * (double)1000) {
        if (!bvestats.turned_off_irreg_gate) {
            verb_print(1, "[occ-bve] turning off kitten-based irreg gate detection, added lits: "
                << print_value_kilo_mega(bvestats.kitlits_added, false));
        }
        bvestats.turned_off_irreg_gate = true;
        return false;
    }
    bvestats.irreg_gate_tried++;
    if (bvestats.irreg_gate_tried % 2500 == 0)
        verb_print(1, "[occ-bve] irreg-gate-find"
               << " lits: " << bvestats.kitlits_added/1000.0 << " / " << (double)solver->conf.global_timeout_multiplier * (double)solver->conf.picosat_gate_limitK * 30.0
               << " ticksM: " << bvestats.kit_ticks/1000000.0);

    if (a.size() + b.size() > solver->conf.varelim_irreg_gate_occ_cutoff) return false;

    bool found = false;
    out_a.clear();
    out_b.clear();

    if (!kit) kit = kitten_init();
    kitten_clear(kit);
    kitten_track_antecedents(kit);
    kit_id_to_watch.clear();
    add_kitten_cls(a, elim_lit);
    const uint32_t a_cnt = kit_id_to_watch.size();
    add_kitten_cls(b, elim_lit);

    kitten_set_ticks_limit(kit,
        (uint64_t)solver->conf.varelim_irreg_gate_confl_limit * 1000ULL);
    const int ret = kitten_solve(kit);
    bvestats.kit_ticks += kitten_current_ticks(kit);
    if (ret == 20) {
        kitten_compute_clausal_core(kit, nullptr);
        kit_core_marks.assign(kit_id_to_watch.size(), 0);
        kitten_traverse_core_ids(kit, this, occ_gate_core_id_cb);
        for(uint32_t i = 0; i < kit_id_to_watch.size(); i++) {
            if (!kit_core_marks[i]) continue;
            if (i < a_cnt) out_a.push(kit_id_to_watch[i]);
            else out_b.push(kit_id_to_watch[i]);
        }
        found = true;
        resolve_gate = true;
    }

    //A core that only used one polarity means that polarity's clauses are UNSAT
    //once the pivot is stripped, i.e. the pivot is implied. That unit is worth
    //much more than the gate.
    Lit unit = lit_Undef;
    bool have_chain = false;
    if (found && solver->conf.varelim_irreg_gate_unit) {
        if (out_b.empty() && !out_a.empty()) unit = elim_lit;
        else if (out_a.empty() && !out_b.empty()) unit = ~elim_lit;
    }
    if (unit != lit_Undef) {
        have_chain = build_core_unit_chain(unit);
        if (!have_chain) bvestats.irreg_gate_units_no_chain++;
    }

    if (have_chain) {
        bvestats.irreg_gate_units++;
        gate_gave_unit = true;
        resolve_gate = false;
        out_a.clear();
        out_b.clear();
        verb_print(3, "[occ] irregular gate core is one-sided, unit: " << unit);

        for(uint32_t i = 0; i+1 < gate_lemmas.size(); i++) {
            const auto& lem = gate_lemmas[i];
            *solver->frat << add << lem.id << lem.lits << fratchain << lem.hints << fin;
        }
        GateLemma& last = gate_lemmas.back();
        add_varelim_resolvent(last.lits, ClauseStats(), last.hints);
        for(uint32_t i = 0; i+1 < gate_lemmas.size(); i++) {
            const auto& lem = gate_lemmas[i];
            *solver->frat << del << redcl << lem.id << lem.lits << fin;
        }
        return false;
    }
    bvestats.irreg_gate_found += found;
    if (found) verb_print(3, "[occ] Found irregular gate for " << elim_lit << " with " << out_a.size() << " cls in A and " << out_b.size() << " cls in B");

    return found;
}

bool OccSimplifier::find_or_gate(
    Lit elim_lit
    , watch_subarray_const a
    , watch_subarray_const b
    , vec<Watched>& out_a
    , vec<Watched>& out_b
) {
    bool found = false;
    out_a.clear();
    out_b.clear();

    assert(to_clear.empty());
    for(const Watched w: a) {
        if (w.is_bin()) {
            SLOW_DEBUG_DO(assert(!w.red()));
            seen[(~w.lit2()).toInt()] = w.get_id();
            to_clear.push_back(~w.lit2());
        }
    }

    //Have to find the corresponding gate. Finding one is good enough
    for(const Watched w: b) {
        if (w.is_bin()) {
            continue;
        }

        if (w.is_clause()) {
            SLOW_DEBUG_DO(assert(!solver->redundant_or_removed(w)));
            Clause* cl = solver->cl_alloc.ptr(w.get_offset());

            assert(cl->size() > 2);
            bool OK = true;
            for(const Lit lit: *cl) {
                if (lit != ~elim_lit) {
                    if (!seen[lit.toInt()]) {
                        OK = false;
                        break;
                    }
                }
            }

            //Found all lits inside
            if (OK) {
                out_b.push(w);
                for(const Lit lit: *cl) {
                    if (lit != ~elim_lit) {
                        out_a.push(Watched(~lit, false, seen[lit.toInt()]));
                    }
                }
                found = true;
                break;
            }
        }
    }

    for(Lit l: to_clear) {
        seen[l.toInt()] = 0;
    }
    to_clear.clear();

    return found;
}

bool OccSimplifier::find_ite_gate(
    Lit elim_lit
    , watch_subarray_const a
    , watch_subarray_const b
    , vec<Watched>& out_a
    , vec<Watched>& out_b
    , vec<Watched>* out_a_all
) {
    int limit = solver->conf.varelim_gate_find_limit;
    bool found = false;
    out_a.clear();
    out_b.clear();

    //gate description we are looking for where "a" is being defined
    // as  x -> (a=f)
    //    -x -> (a=g)
    // these translate to:
    // -a V  f V -x
    // -a V  g V  x
    //  a V -f V -x
    //  a V -g V  x
    //where elim_lit = -a
    //      lits[0]  =  f
    //      lits[1]  = -x
    //      lits[2]  =  g
    Lit lits[3];
    assert(to_clear.empty());
    for(uint32_t i = 0; i < a.size() && limit >= 0; i++, limit--) {
        const Watched& w = a[i];
        if (w.is_bin() || w.is_bnn()) {
            //recover_ite_gates() has the redundant ones, too
            SLOW_DEBUG_DO(if (w.is_bin()) assert(!w.red() || out_a_all));
            continue;
        }

        assert(w.is_clause());
        SLOW_DEBUG_DO(assert(!solver->redundant_or_removed(w)));
        Clause* cl = solver->cl_alloc.ptr(w.get_offset());
        if (cl->size() != 3) {
            continue;
        }

        //Clear seen
        for(const auto& l: to_clear) {
            seen[l.var()] = 0;
        }
        to_clear.clear();
        out_a.push(w);

        //Set up base
        uint32_t at = 0;
        for(const auto& l: *cl) {
            if (l == elim_lit) {
                continue;
            }
            lits[at++] = l;
            seen[l.var()] = 1;
            to_clear.push_back(l);
        }
        assert(at == 2);

        //Find 2nd base: -a V  g V  x
        for(uint32_t j = i+1; j < a.size(); j++, limit--) {
            const Watched& w2 = a[j];
            if (w2.is_bin()) {
                continue;
            }
            Clause* cl2 = solver->cl_alloc.ptr(w2.get_offset());
            if (cl2->size() != 3) {
                continue;
            }

            uint32_t match = 0;
            bool ok = false;
            bool ok2 = false;
            for(const auto& l: *cl2) {
                match += seen[l.var()];
                if (l == ~lits[1]) {
                    ok = true;
                }
                if (l == ~lits[2]) {
                    ok2 = true;
                }
            }
            if (match != 1) {
                continue;
            }

            if (!ok && !ok2) {
                continue;
            }
            if (!ok && ok2) {
                std::swap(lits[0], lits[1]);
            }

            //Make elim_lit 1st position
            if (elim_lit == (*cl2)[1]) {
                std::swap((*cl2)[0], (*cl2)[1]);
            }
            if (elim_lit == (*cl2)[2]) {
                std::swap((*cl2)[0], (*cl2)[2]);
            }

            //Make ~lits[1] (i.e. x) 2nd position
            if (~lits[1] == (*cl2)[2]) {
                std::swap((*cl2)[2], (*cl2)[1]);
            }
            lits[2] = (*cl2)[2];

            std::sort(cl2->begin(), cl2->end());
            seen[lits[2].var()] = 1;
            to_clear.push_back(lits[2]);
            out_a.push(w2);
            break;
        }

        if (out_a.size() != 2) {
            continue;
        }

        out_b.clear();
        bool got_mf_v_mx = false;
        bool got_mg_v_x = false;
        for(uint32_t j = 0; j < b.size(); j++, limit--) {
            const Watched& w2 = b[j];
            if (w2.is_bin()) {
                continue;
            }
            Clause* cl2 = solver->cl_alloc.ptr(w2.get_offset());
            if (cl2->size() != 3) {
                continue;
            }
            uint32_t match = 0;
            for(const auto& l: *cl2) {
                match += seen[l.var()];
            }
            if (match != 2) {
                continue;
            }

            //Make ~elim_lit 1st position
            if (~elim_lit == (*cl2)[1]) {
                std::swap((*cl2)[0], (*cl2)[1]);
            }
            if (~elim_lit == (*cl2)[2]) {
                std::swap((*cl2)[0], (*cl2)[2]);
            }

            //Make lits[1].var() (i.e. (~)x) 2nd position
            if (lits[1].var() == (*cl2)[2].var()) {
                std::swap((*cl2)[1], (*cl2)[2]);
            }

            //it's -x here, so must have -f i.e. ~lits[0]
            //  a V -f V -x
            if ((*cl2)[1] == lits[1] &&
                (*cl2)[2] == ~lits[0] &&
                !got_mf_v_mx)
            {
                std::sort(cl2->begin(), cl2->end());
                out_b.push(w2);
                got_mf_v_mx = true;
                continue;
            }

            //it's x here, so must have -g i.e. ~lits[2]
            if ((*cl2)[1] == ~lits[1] &&
                (*cl2)[2] == ~lits[2] &&
                !got_mg_v_x)
            {
                std::sort(cl2->begin(), cl2->end());
                out_b.push(w2);
                got_mg_v_x = true;
                continue;
            }
            std::sort(cl2->begin(), cl2->end());

            if (got_mf_v_mx && got_mg_v_x) {
                break;
            }
        }
        if (got_mf_v_mx && got_mg_v_x) {
            found = true;
            if (out_a_all == nullptr) {
                break;
            } else {
                assert(out_a.size() == 2);
                out_a_all->push(out_a[0]);
                out_a_all->push(out_a[1]);
            }
        }
    }

    if (limit < 0) {
        bvestats.gatefind_timeouts++;
    }

    for(Lit l: to_clear) {
        seen[l.var()] = 0;
    }
    to_clear.clear();

    if (found && out_a_all == nullptr) {
        assert(out_a.size() == 2);
        assert(out_b.size() == 2);
        std::sort(out_a.begin(), out_a.end(), sort_smallest_first(solver->cl_alloc, tie_occ()));
        std::sort(out_b.begin(), out_b.end(), sort_smallest_first(solver->cl_alloc, tie_occ()));
    }

    if (found) resolve_gate = true;
    return found;
}

bool OccSimplifier::find_equivalence_gate(
    [[maybe_unused]] Lit elim_lit
    , watch_subarray_const a
    , watch_subarray_const b
    , vec<Watched>& out_a
    , vec<Watched>& out_b
) {
    assert(to_clear.empty());
    bool found = false;
    out_a.clear();
    out_b.clear();

    for(const Watched& w: a) {
        if (w.is_bin()) {
            SLOW_DEBUG_DO(assert(!w.red()));
            seen[w.lit2().toInt()] = w.get_id();
            to_clear.push_back(w.lit2());
        }
    }

    for(const Watched& w: b) {
        if (w.is_bin()) {
            SLOW_DEBUG_DO(assert(!w.red()));
            if (seen[(~w.lit2()).toInt()]) {
                out_b.push(w);
                out_a.push(Watched(~w.lit2(), false, seen[(~w.lit2()).toInt()]));
                found = true;
                break;
            }
        }
    }

    for(const auto& l: to_clear) seen[l.toInt()] = 0;
    to_clear.clear();

    return found;
}

bool OccSimplifier::find_xor_gate(
    [[maybe_unused]] Lit elim_lit
    , watch_subarray_const a
    , watch_subarray_const b
    , vec<Watched>& out_a
    , vec<Watched>& out_b
) {
    assert(to_clear.empty());
    bool found = false;
    int limit = solver->conf.varelim_gate_find_limit;
    out_a.clear();
    out_b.clear();
    assert(toclear_marked_cls.empty());
    assert(parities_found.empty());

    uint32_t maxsize = solver->conf.xor_gate_find_maxsize;
    maxsize = std::min((int)maxsize, (int)std::log2(a.size())+1);
    maxsize = std::min((int)maxsize, (int)std::log2(b.size())+1);

    bool parity;
    uint32_t size;
    uint32_t tofind;
    for(uint32_t j = 0; j < a.size() && limit >= 0; j++, limit--) {
        const Watched& w = a[j];
        if (w.is_bin()) {
            continue;
        }

        assert(w.is_clause());
        Clause* cl = solver->cl_alloc.ptr(w.get_offset());
        if (cl->size() > maxsize || cl->stats.marked_clause || cl->red()) {
            continue;
        }
        size = cl->size();
        tofind = 1ULL<<(size-1);

        //Clear seen
        for(const auto& l: to_clear) {
            seen[l.var()] = 0;
        }
        to_clear.clear();

        parity = 0;
        for(const auto& l: *cl) {
            seen [l.var()] = 1;
            to_clear.push_back(l);
            parity ^= l.sign();
        }
        out_a.clear();
        out_a.push(w);
        cl->stats.marked_clause = 1;
        toclear_marked_cls.push_back(cl);
        std::sort(cl->begin(), cl->end());
        uint32_t val = 0;
        for(uint32_t i2 = 0; i2 < cl->size(); i2 ++) {
            if ((*cl)[i2].sign()) {
                val += 1 << i2;
            }
        }
        parities_found.clear();
        parities_found.insert(val);

        for(uint32_t i = j+1; i < a.size(); i++) {
            const Watched& w2 = a[i];
            if (w2.is_bin()) continue;

            assert(w2.is_clause());
            Clause* cl2 = solver->cl_alloc.ptr(w2.get_offset());
            SLOW_DEBUG_DO(assert(!cl2->red()));
            if (cl2->size() != size || cl2->stats.marked_clause) continue;

            bool this_cl_ok = true;
            bool myparity = 0;
            for(const auto& l2: *cl2) {
                if (!seen[l2.var()]) {
                    this_cl_ok = false;
                    break;
                }
                myparity ^= l2.sign();
            }

            if (this_cl_ok && myparity == parity) {
                cl2->stats.marked_clause = 1;
                toclear_marked_cls.push_back(cl2);
                std::sort(cl2->begin(), cl2->end());
                val = 0;
                for(uint32_t i2 = 0; i2 < cl2->size(); i2 ++) {
                    if ((*cl2)[i2].sign()) {
                        val += 1 << i2;
                    }
                }
                if (!parities_found.count(val)) {
                    out_a.push(w2);
                    parities_found.insert(val);
                }
            }
        }

        //Early abort, we should have found 3 by now
        if (parities_found.size() != tofind/2) {
            continue;
        }

        out_b.clear();
        for(uint32_t i = 0; i < b.size(); i++, limit--) {
            const Watched& w2 = b[i];
            if (w2.is_bin()) {
                continue;
            }
            assert(w2.is_clause());
            Clause* cl2 = solver->cl_alloc.ptr(w2.get_offset());
            SLOW_DEBUG_DO(assert(!cl2->red()));
            if (cl2->size() != size || cl2->stats.marked_clause) {
                continue;
            }
            bool this_cl_ok = true;
            bool myparity = 0;
            for(const auto& l2: *cl2) {
                if (!seen[l2.var()]) {
                    this_cl_ok = false;
                    break;
                }
                myparity ^= l2.sign();
            }
            if (this_cl_ok && myparity == parity) {
                cl2->stats.marked_clause = 1;
                toclear_marked_cls.push_back(cl2);
                std::sort(cl2->begin(), cl2->end());
                val = 0;
                for(uint32_t i2 = 0; i2 < cl2->size(); i2 ++) {
                    if ((*cl2)[i2].sign()) {
                        val += 1 << i2;
                    }
                }
                if (!parities_found.count(val)) {
                    out_b.push(w2);
                    parities_found.insert(val);
                }
            }
            uint32_t so_far = parities_found.size();

            if (so_far == tofind) {
                found = true;
                break;
            }

            //Early abort -- there is not enough left in "b" to be able to do work
            if (tofind-so_far > (b.size() - i - 1)) {
                break;
            }
        }
        if (found) {
            break;
        }
    }

    if (limit < 0) {
        bvestats.gatefind_timeouts++;
    }

    //Clear seen
    for(const auto& l: to_clear) {
        seen[l.var()] = 0;
    }
    to_clear.clear();

    //Clear cl markings
    for(const auto& cl: toclear_marked_cls) {
        cl->stats.marked_clause = 0;
    }
    toclear_marked_cls.clear();
    parities_found.clear();


    if (found) {
        assert(out_a.size() == tofind/2);
        assert(out_b.size() == tofind/2);
        std::sort(out_a.begin(), out_a.end(), sort_smallest_first(solver->cl_alloc, tie_occ()));
        std::sort(out_b.begin(), out_b.end(), sort_smallest_first(solver->cl_alloc, tie_occ()));
    } else {
        out_a.clear();
        out_b.clear();
    }

    return found;
}

bool OccSimplifier::try_remove_lit_via_occurrence_simpl(
    const OccurClause& occ_cl)
{
    assert(solver->decision_level() == 0);
    assert(solver->prop_at_head());
    if (occ_cl.ws.is_bin()) return false;

    solver->new_decision_level();
    *limit_to_decrease -= 1;
    Clause* cl = solver->cl_alloc.ptr(occ_cl.ws.get_offset());
    assert(!cl->get_removed());
    assert(!cl->freed());

    bool conflicted = false;
    bool found_it = false;
    bool can_remove_cl = false;
    occ_vivif_hints.clear();
    solver->last_occ_confl_id = 0;
    solver->last_occ_confl_units.clear();
    for(Lit l: *cl) {
        if (l != occ_cl.lit) l = ~l;
        else found_it = true;

        const lbool val = solver->value(l);
        if (val == l_False) {
            //either  it's the ORIG lit -- then the lit can be removed
            if (l == occ_cl.lit) {
                conflicted = true;
            } else { //it's an INVERTED lit -- then the whole clause can be removed.
                assert(false && "Not possible, we cleaned up the clauses from satisfied");
            }
            break;
        }
        if (val == l_Undef) solver->enqueue<true>(l);
    }

    //No conflict at decision level 0, let's propagate
    if (!conflicted && !can_remove_cl) {
        assert(found_it);
        //Own sub-budget: one clause must not be able to eat the whole round's
        int64_t sub_limit = std::min<int64_t>(
            *limit_to_decrease, solver->conf.occ_lit_rem_one_cl_limit);
        const int64_t before = sub_limit;
        conflicted = !solver->propagate_occur<true>(&sub_limit);
        *limit_to_decrease -= before - sub_limit;
    }
    if (conflicted && solver->frat->enabled()) {
        //strict chain for the vivified clause: units, the original clause
        //(unit-propagating the kept lit), the propagations, the conflict
        vector<int32_t> units, rsns;
        for(const Lit l: *cl) {
            if (solver->value(l) != l_Undef && solver->var_data[l.var()].level == 0) {
                assert(solver->unit_cl_IDs[l.var()] != 0);
                units.push_back(solver->unit_cl_IDs[l.var()]);
            }
        }
        solver->collect_trail_seg_hints(
            solver->trail_begin_of_level(0), units, rsns);
        occ_vivif_hints = units;
        occ_vivif_hints.push_back(cl->stats.id);
        occ_vivif_hints.insert(occ_vivif_hints.end(), rsns.begin(), rsns.end());
        if (solver->last_occ_confl_id != 0) {
            occ_vivif_hints.insert(occ_vivif_hints.end(),
                solver->last_occ_confl_units.begin(),
                solver->last_occ_confl_units.end());
            occ_vivif_hints.push_back(solver->last_occ_confl_id);
        }
    }
    solver->cancel_until<false, true>(0);

    assert(solver->decision_level() == 0);
    return conflicted;
}

int32_t OccSimplifier::watch_cl_id(const Watched& w) const {
    return w.is_bin() ? w.get_id() : solver->cl_alloc.ptr(w.get_offset())->stats.id;
}

uint32_t OccSimplifier::watch_cl_size(const Watched& w) const {
    return w.is_bin() ? 2 : solver->cl_alloc.ptr(w.get_offset())->size();
}

bool OccSimplifier::has_too_long_cl(const vec<Watched>& ws) const {
    const uint32_t lim = solver->conf.varelim_max_cls_size;
    if (lim == 0) return false;
    for(const auto& w: ws) {
        if (!w.is_clause()) continue;
        if (solver->cl_alloc.ptr(w.get_offset())->size() > lim) return true;
    }
    return false;
}

//One resolution walks both antecedents in full, so charge that, not a constant.
bool OccSimplifier::bve_charge_resolution(const uint32_t pos_sz, const uint32_t neg_sz)
{
    *limit_to_decrease -= (int64_t)pos_sz + (int64_t)neg_sz + 3;
    if (*limit_to_decrease < -10LL*1000LL) {
        bve_why.rej_timeout++;
        bve_trace_reason = "t-out";
        return true;
    }
    return false;
}

//Diagnostic split of BVE's early-abort: which of the three bounds tripped.
//dummy is the resolvent we were about to add.
bool OccSimplifier::bve_abort_resolvent(const uint32_t limit)
{
    if (resolvents.size()+1 > limit) {
        bve_why.rej_too_many_res++;
        bve_why.rej_too_many_res_lim_sum += limit;
        bve_trace_reason = "too-many-res";
        return true;
    }
    if (solver->conf.velim_resolvent_too_large != -1
        && (int)dummy.size() > solver->conf.velim_resolvent_too_large
    ) {
        bve_why.rej_res_too_large++;
        bve_why.rej_res_too_large_sz_sum += dummy.size();
        bve_trace_reason = "res-too-large";
        return true;
    }
    if (*limit_to_decrease < -10LL*1000LL) {
        bve_why.rej_timeout++;
        bve_trace_reason = "t-out";
        return true;
    }
    return false;
}

bool OccSimplifier::generate_resolvents_weakened(
    vector<Lit>& tmp_poss,
    vector<Lit>& tmp_negs,
    vec<Watched>& tmp_poss2,
    vec<Watched>& tmp_negs2,
    Lit lit,
    uint32_t limit)
{
    size_t poss_start = 0;
    size_t pos_at = 0;
    for (uint32_t i = 0; i < tmp_poss.size(); i++, pos_at++) {
        poss_start = i;
        while (tmp_poss[i] != lit_Undef) i++;
        *limit_to_decrease -= 3;

        size_t negs_start = 0;
        size_t negs_at = 0;
        for (uint32_t i2 = 0; i2 < tmp_negs.size(); i2++, negs_at++) {
            negs_start = i2;
            while (tmp_negs[i2] != lit_Undef) i2++;

            //Before the 'continue's below: they skip the resolvent-count bound
            if (bve_charge_resolution(i-poss_start, i2-negs_start)) return false;

            //Resolve the two weakened clauses
            dummy.clear();
            for (uint32_t x = poss_start; x < i; x++) {
                const Lit l = tmp_poss[x];
                if (l == lit) continue;
                seen[l.toInt()] = 1;
                dummy.push_back(l);
            }

            bool tautological = false;
            for (uint32_t x = negs_start; x < i2; x++) {
                const Lit l = tmp_negs[x];
                if (l == ~lit) continue;
                if (seen[(~l).toInt()]) {
                    tautological = true;
                    break;
                }

                if (!seen[l.toInt()]) {
                    dummy.push_back(l);
                    seen[l.toInt()] = 1;
                }
            }

            for (uint32_t x = poss_start; x < i; x++) seen[tmp_poss[x].toInt()] = 0;
            for (uint32_t x = negs_start; x < i2; x++) seen[tmp_negs[x].toInt()] = 0;
            if (tautological) continue;
            if (solver->satisfied(dummy)) continue;

            tautological = resolve_clauses(tmp_poss2[pos_at], tmp_negs2[negs_at], lit);
            if (tautological) continue;

            if (dummy.size() == 1) {
                elim_unit_resolvents.push_back({dummy[0],
                    {watch_cl_id(tmp_poss2[pos_at]), watch_cl_id(tmp_negs2[negs_at])}});
                continue;
            }

            //Early-abort or over time
            if (bve_abort_resolvent(limit)) return false;

            ClauseStats stats;
            resolvents.add_resolvent(dummy, stats,
                {watch_cl_id(tmp_poss2[pos_at]), watch_cl_id(tmp_negs2[negs_at])});
        }
    }

    return true;
}

bool OccSimplifier::generate_resolvents(
    vec<Watched>& tmp_poss,
    vec<Watched>& tmp_negs,
    Lit lit,
    uint32_t limit)
{
    for (const auto& pos : tmp_poss) {
        *limit_to_decrease -= 3;
        #ifdef SLOW_DEBUG
        assert(!solver->redundant_or_removed(pos));
        #endif
        const uint32_t pos_sz = watch_cl_size(pos);

        for (const auto& neg : tmp_negs) {
            assert(!solver->redundant_or_removed(neg));

            //Before the 'continue's below: they skip the resolvent-count bound
            if (bve_charge_resolution(pos_sz, watch_cl_size(neg))) return false;

            //Resolve the two clauses
            if (resolve_clauses(pos, neg, lit)) continue;
            if (solver->satisfied(dummy)) continue;
            if (weaken_time_limit > 0 && check_taut_weaken_dummy(lit.var())) continue;


            //CaDiCaL's elim_propagate: a unit resolvent is free, it does not
            //count against the bound and is kept even if elimination fails
            if (dummy.size() == 1) {
                elim_unit_resolvents.push_back({dummy[0],
                    {watch_cl_id(pos), watch_cl_id(neg)}});
                continue;
            }

            //Early-abort or over time
            if (bve_abort_resolvent(limit)) return false;

            //Calculate new clause stats
            ClauseStats stats;
            if (pos.is_bin() && neg.is_clause()) {
                stats = solver->cl_alloc.ptr(neg.get_offset())->stats;
            } else if (neg.is_bin() && pos.is_clause()) {
                stats = solver->cl_alloc.ptr(pos.get_offset())->stats;
            } else if (neg.is_clause() && pos.is_clause()) {
                stats = ClauseStats::combine_stats(
                    solver->cl_alloc.ptr(pos.get_offset())->stats,
                    solver->cl_alloc.ptr(neg.get_offset())->stats);
            }
            resolvents.add_resolvent(dummy, stats, {watch_cl_id(pos), watch_cl_id(neg)});
        }
    }

    return true;
}

void OccSimplifier::get_antecedents(
    const vec<Watched>& gates,
    const vec<Watched>& full_set,
    vec<Watched>& output)
{
    //both of gates and full_set are strictly sorted and cleaned from REDundant
    output.clear();
    uint32_t j = 0;
    for(const auto& w : full_set) {
        if (solver->redundant_or_removed(w)) continue;
        if (j < gates.size()) {
            if (gates[j] == w) {
                j++;
                continue;
            }
        }
        output.push(w);
    }

    assert(output.size() == full_set.size() - gates.size());
}

void OccSimplifier::clean_from_red_or_removed(
    const vec<Watched>& in,
    vec<Watched>& out)
{
    out.clear();
    for(const auto& w: in) {
        assert(w.get_type() == WatchType::watch_clause_t || w.get_type() == WatchType::watch_binary_t);
        if (!solver->redundant_or_removed(w)) {
            out.push(w);
        }
    }
}

void OccSimplifier::clean_from_satisfied(vec<Watched>& in)
{
    uint32_t j = 0;
    uint32_t i = 0;
    for(; i < in.size(); i++) {
        const Watched& w = in[i];
        if (w.is_bin()) {
            if (solver->value(w.lit2()) == l_Undef) in[j++] = in[i];
            continue;
        }

        assert(w.is_clause());
        if (!solver->satisfied(w.get_offset())) in[j++] = in[i];
    }
    in.shrink(i-j);
}

void OccSimplifier::weaken(const Lit lit, const vec<Watched>& in, vector<Lit>& out)
{
    auto* old_limit_to_decrease = limit_to_decrease;
    limit_to_decrease = &weaken_time_limit;

    out.clear();
    uint32_t at = 0;
    for(const auto& c: in) {
        uint32_t orig_sz;
        if (c.is_bin()) {
            out.push_back(lit);
            out.push_back(c.lit2());
            seen[c.lit2().toInt()] = 1;
            to_clear.push_back(c.lit2());
            orig_sz = 2;
        } else if (c.is_clause()) {
            const Clause* cl = solver->cl_alloc.ptr(c.get_offset());
            for(auto const& l: *cl) {
                if (l != lit) {
                    seen[l.toInt()] = 1;
                    to_clear.push_back(l);
                }
                out.push_back(l);
            }
            orig_sz = cl->size();
        } else { release_assert(false); }

        const bool too_long = solver->conf.weaken_max_cls_size != 0
            && orig_sz > solver->conf.weaken_max_cls_size;
        for(uint32_t i = at; !too_long && i < out.size() && *limit_to_decrease > 0; i++) {
            const Lit l = out[i];
            if (l == lit) continue;
            *limit_to_decrease -= 50;
            *limit_to_decrease -= solver->watches[l].size();
            for(auto const& w: solver->watches[l]) {
                if (!w.is_bin() || w.red()) continue;
                if (w.lit2().var() == lit.var()) continue;
                if (seen[(~w.lit2()).toInt()] || seen[w.lit2().toInt()]) continue;
                Lit toadd = ~w.lit2();
                out.push_back(toadd);
                seen[(toadd).toInt()] = 1;
                to_clear.push_back(toadd);
            }
        }
        out.push_back(lit_Undef);
        for(auto const &l: to_clear) seen[l.toInt()] = 0;
        to_clear.clear();
        at = out.size();
    }

    limit_to_decrease = old_limit_to_decrease;
}

bool OccSimplifier::check_taut_weaken_dummy(const uint32_t dontuse)
{
    weaken_dummy = dummy;
    for(auto const& l: weaken_dummy) seen[l.toInt()] = 1;

    bool taut = false;
    for(uint32_t i = 0; i < weaken_dummy.size(); i++) {
        const Lit l = weaken_dummy[i];
        assert(l.var() != dontuse);
        if (taut) break;
        //charge the whole watch list: this was 8% of total time in perf
        weaken_time_limit -= 1 + (int64_t)solver->watches[l].size();
        for(auto const& w: solver->watches[l]) {
            if (!w.is_bin() || w.red()) continue;
            const Lit toadd = ~w.lit2();
            if (seen[toadd.toInt()]) continue;
            if (seen[(~toadd).toInt()]) {
                taut = true;
                break;
            }
            if (toadd.var() == dontuse) continue;
            seen[(toadd).toInt()] = 1;
            weaken_dummy.push_back(toadd);
        }
    }
    for(auto const& l: weaken_dummy) seen[l.toInt()] = 0;
    return taut;
}

//Return true if it worked
//Wrapper only for the per-variable trace: one line per elimination attempt,
//with the cutoff that refused it. Diff two runs' [bve-try] lines to find the
//first variable where two BVE implementations disagree.
bool OccSimplifier::test_elim_and_fill_resolvents(const uint32_t var)
{
    if (solver->conf.verbosity < 4) return test_elim_and_fill_resolvents_inner(var);

    bve_trace_reason = "OK";
    bve_trace_gate = "-";
    bve_trace_pos = bve_trace_neg = bve_trace_lim = 0;
    const bool ret = test_elim_and_fill_resolvents_inner(var);
    cout << solver->conf.prefix << "[bve-try] v " << (var+1)
        << " pos " << bve_trace_pos << " neg " << bve_trace_neg
        << " gate " << bve_trace_gate
        << " res " << resolvents.size() << "/" << bve_trace_lim
        << " -> " << (ret ? "OK" : bve_trace_reason) << endl;
    return ret;
}

bool OccSimplifier::test_elim_and_fill_resolvents_inner(const uint32_t var)
{
    bve_why.entered++;
    assert(solver->ok);
    assert(solver->var_data[var].removed == Removed::none);
    assert(solver->value(var) == l_Undef);
    resolvents.clear();
    elim_unit_resolvents.clear();
    const Lit lit = Lit(var, false);

    //Gather data
    #ifdef CHECK_N_OCCUR
    if (n_occurs[Lit(var, false).toInt()] != calc_data_for_heuristic(Lit(var, false))) {
        cout << "lit " << Lit(var, false) << endl;
        cout << "n_occ is: " << n_occurs[Lit(var, false).toInt()] << endl;
        cout << "calc is: " << calc_data_for_heuristic(Lit(var, false)) << endl;
        assert(false);
    }

    if (n_occurs[Lit(var, true).toInt()] != calc_data_for_heuristic(Lit(var, true))) {
        cout << "lit " << Lit(var, true) << endl;
        cout << "n_occ is: " << n_occurs[Lit(var, true).toInt()] << endl;
        cout << "calc is: " << calc_data_for_heuristic(Lit(var, true)) << endl;
    }
    #endif
    uint32_t pos = n_occurs[Lit(var, false).toInt()];
    uint32_t neg = n_occurs[Lit(var, true).toInt()];

    //set-up
    clean_from_red_or_removed(solver->watches[lit], poss);
    clean_from_red_or_removed(solver->watches[~lit], negs);
    assert(poss.size() == pos);
    assert(negs.size() == neg);
    clean_from_satisfied(poss);
    clean_from_satisfied(negs);
    pos = poss.size();
    neg = negs.size();

    //Pure literal, no resolvents
    //we look at "pos" and "neg" (and not poss&negs) because we don't care about redundant clauses
    bve_trace_pos = pos; bve_trace_neg = neg;
    if (pos == 0 || neg == 0) {
        bve_why.pure_lit++;
        bve_trace_gate = "pure";
        return true;
    }


    //Too expensive to check, it's futile. What costs us is the number of
    //resolutions we are about to attempt, which is pos*neg -- so bound that.
    //
    //CaDiCaL's elimocclim caps the *larger* polarity instead (elimocclim=100),
    //and that refuses one-sided variables: a variable with 1 occurrence in one
    //polarity and 300 in the other is a definition, it produces at most 300
    //resolvents against a budget of pos+neg=301, so it always resolves away for
    //free. Refusing those stalls the elimination cascade on circuit CNFs -- the
    //chain of definitions stops unrolling and everything downstream stays.
    //Kept as varelim_occ_cutoff (off by default) for anyone who wants it back.
    if ((uint64_t)pos * (uint64_t)neg > solver->conf.varelim_occ_prod_cutoff) {
        bve_why.rej_occ_cutoff++;
        bve_why.rej_occ_cutoff_max_sum += std::max(pos, neg);
        bve_why.rej_occ_cutoff_min_sum += std::min(pos, neg);
        bve_trace_reason = "occ-lim";
        return false;
    }
    if (solver->conf.varelim_occ_cutoff != 0
        && std::max(pos, neg) > solver->conf.varelim_occ_cutoff
    ) {
        bve_why.rej_occ_cutoff++;
        bve_why.rej_occ_cutoff_max_sum += std::max(pos, neg);
        bve_why.rej_occ_cutoff_min_sum += std::min(pos, neg);
        bve_trace_reason = "occ-lim";
        return false;
    }

    //Resolving against these costs their full length and the resolvent is over
    //velim_resolvent_too_large anyway
    if (has_too_long_cl(poss) || has_too_long_cl(negs)) {
        bve_why.rej_cls_too_long++;
        bve_trace_reason = "cls-too-long";
        return false;
    }

    // A smaller OR gate will lead to less BIN (and 1 long) clause.
    //The total size of the resolvent is
    // |G_a|*|R_NOTa| + |G_NOTa|*|R_a|.
    // Let's say it's [50,50], gate is short, [1,2]
    // 1 * 48 + 2* 49 = 146
    // Let's say it's [50,50], gate is lomg, [1,6]
    // 1 * 44 + 6* 49 =  338
    // So must sort smallest first to find the short gate first!

    std::sort(poss.begin(), poss.end(), sort_smallest_first(solver->cl_alloc, tie_occ()));
    std::sort(negs.begin(), negs.end(), sort_smallest_first(solver->cl_alloc, tie_occ()));


    // see:  http://baldur.iti.kit.edu/sat/files/ex04.pdf
    bool gates = false;
    resolve_gate = false;
    gate_gave_unit = false;
    if (find_equivalence_gate(lit, poss, negs, gates_poss, gates_negs)) {
        gates = true; bve_why.gate_eq++; bve_trace_gate = "eq";
    } else if (find_or_gate(lit, poss, negs, gates_poss, gates_negs)) {
        gates = true; bve_why.gate_or++; bve_trace_gate = "or";
    } else if (find_or_gate(~lit, negs, poss, gates_negs, gates_poss)) {
        gates = true; bve_why.gate_or++; bve_trace_gate = "or~";
    } else if (find_ite_gate(lit, poss, negs, gates_poss, gates_negs)) {
        gates = true; bve_why.gate_ite++; bve_trace_gate = "ite";
    } else if (find_ite_gate(~lit, negs, poss, gates_negs, gates_poss)) {
        gates = true; bve_why.gate_ite++; bve_trace_gate = "ite~";
    } else if (find_xor_gate(lit, poss, negs, gates_poss, gates_negs)) {
        gates = true; bve_why.gate_xor++; bve_trace_gate = "xor";
    } else if (find_irreg_gate(lit, poss, negs, gates_poss, gates_negs)) {
        gates = true; bve_why.gate_irreg++; bve_trace_gate = "irreg";
    }

    //find_irreg_gate turned the pivot into a unit instead of a gate: it has
    //already propagated, so poss/negs are stale. Retry the var in a later round.
    if (gate_gave_unit) { bve_why.rej_gate_unit++; bve_trace_reason = "gate-unit"; return false; }

    if (gates && solver->conf.verbosity > 5) {
        cout << "Elim on gate, lit: " << lit << " g poss: ";
        for(const auto& w: gates_poss) {
            if (w.is_clause()) {
                cout << " [" << *solver->cl_alloc.ptr(w.get_offset()) << "], ";
            } else {
                cout << w << ", ";
            }
        }
        cout << " -- g negs: ";
        for(const auto& w: gates_negs) {
            cout << w << ", ";
        }
        cout << endl;
    }

    std::sort(gates_poss.begin(), gates_poss.end(), sort_smallest_first(solver->cl_alloc, tie_occ()));
    std::sort(gates_negs.begin(), gates_negs.end(), sort_smallest_first(solver->cl_alloc, tie_occ()));
    //TODO We could just filter negs, poss below
    get_antecedents(gates_negs, negs, antec_negs);
    get_antecedents(gates_poss, poss, antec_poss);

    bool weakened = false;
    if (weaken_time_limit > 0) {
        weakened = true;
        weaken(lit, antec_poss,  antec_poss_weakened);
        weaken(~lit, antec_negs,  antec_negs_weakened);
    }

    uint32_t limit = pos+neg+grow;
    bve_trace_lim = limit;
    bool ret = true;
    if (gates) {
        if (!generate_resolvents(gates_poss, antec_negs, lit, limit)) {
            ret = false;
        } else if (!generate_resolvents(gates_negs, antec_poss, ~lit, limit)) {
            ret = false;
        } else if (resolve_gate &&
            !generate_resolvents(gates_poss, gates_negs, lit, limit)) {
            ret = false;
        }
    } else {
        if (weakened) {
            if (!generate_resolvents_weakened(
                antec_poss_weakened, antec_negs_weakened,
                antec_poss, antec_negs,
                lit, limit)) {
                ret = false;
            }
        } else {
            if (!generate_resolvents(antec_poss, antec_negs, lit, limit)) {
                ret = false;
            }
        }
    }

    //Units found while counting are kept whatever happens, but they invalidate
    //the occurrence lists we just walked, so give up on this variable for now
    if (!elim_unit_resolvents.empty()) {
        bve_why.rej_unit_res++;
        bve_trace_reason = "unit-res";
        add_elim_unit_resolvents();
        return false;
    }

    if (ret) { if (gates) bve_why.ok_gate++; else bve_why.ok_nogate++; }
    return ret;
}

bool OccSimplifier::add_elim_unit_resolvents()
{
    for(const auto& u: elim_unit_resolvents) {
        if (!solver->okay()) break;
        if (solver->value(u.lit) == l_True) continue;
        elim_unit_tmp.clear();
        elim_unit_tmp.push_back(u.lit);
        if (!add_varelim_resolvent(elim_unit_tmp, ClauseStats(), u.parents)) break;
    }
    elim_unit_resolvents.clear();
    return solver->okay();
}

void OccSimplifier::printOccur(const Lit lit) const
{
    for (const auto& w : solver->watches[lit]) {
        if (w.is_bin()) {
            cout << "Bin   --> " << lit << ", " << w.lit2()
                 << "(red: " << w.red() << ")" << endl;
        } else if (w.is_clause()) {
            const Clause& cl = *solver->cl_alloc.ptr(w.get_offset());
            if (cl.get_removed()) continue;
            cout << "Clause--> " << cl
                 << "(red: " << cl.red() << ")"
                 << "(rem: " << cl.get_removed() << ")" << endl;
        }
    }
}

void OccSimplifier::print_var_eliminate_stat(const Lit lit) const
{
    //Eliminate:
    if (solver->conf.verbosity < 5)
        return;

    cout
    << "Eliminating var " << lit
    << " with occur sizes "
    << solver->watches[lit].size() << " , "
    << solver->watches[~lit].size()
    << endl;

    cout << "POS: " << endl;
    printOccur(lit);
    cout << "NEG: " << endl;
    printOccur(~lit);
}

bool OccSimplifier::add_varelim_resolvent(
    vector<Lit>& final_lits
    , const ClauseStats& stats
    , const std::pair<int32_t, int32_t>& parents
) {
    varelim_hints_tmp.clear();
    varelim_hints_tmp.push_back(parents.first);
    varelim_hints_tmp.push_back(parents.second);
    return add_varelim_resolvent(final_lits, stats, varelim_hints_tmp);
}

bool OccSimplifier::add_varelim_resolvent(
    vector<Lit>& final_lits
    , const ClauseStats& stats
    , const vector<int32_t>& hints
) {
    assert(solver->okay());
    assert(solver->prop_at_head());

    bvestats.newClauses++;
    Clause* new_cl = nullptr;

    ClauseStats backup_stats(stats);
    new_cl = solver->add_clause_int(
        final_lits //Literals in new clause
        , false //Is the new clause redundant?
        , &backup_stats//Statistics for this new clause (usage, etc.)
        , false //Should clause be attached if long?
        , &final_lits //Return final set of literals here
        , true, lit_Undef, false, false
        , &hints
    );

    if (solver->okay()) {
        solver->ok = solver->propagate_occur<false>(limit_to_decrease);
    }
    if (!solver->okay()) {
        return false;
    }

    if (new_cl != nullptr) {
        link_in_clause(*new_cl);
        ClOffset offset = solver->cl_alloc.get_offset(new_cl);
        clauses.push_back(offset);
        added_long_cl.push_back(offset);

        // 4 = clause itself
        // 8 = watch (=occur) space
        varelim_linkin_limit_bytes -= (int64_t)final_lits.size()*(4+8);
        varelim_linkin_limit_bytes -= (int64_t)sizeof(Clause);
    } else if (final_lits.size() == 2) {
        n_occurs[final_lits[0].toInt()]++;
        n_occurs[final_lits[1].toInt()]++;
        added_irred_bin.push_back({final_lits[0], final_lits[1], solver->clause_id});

        // 8 = watch space
        varelim_linkin_limit_bytes -= (int64_t)final_lits.size()*(8);
    }

    //Touch every var of the new clause, so we re-estimate
    //elimination complexity for this var
    for(Lit lit: final_lits) {
        #ifdef CHECK_N_OCCUR
        if(n_occurs[lit.toInt()] != calc_data_for_heuristic(lit)) {
            cout << "n_occurs[lit.toInt()]:" << n_occurs[lit.toInt()] << endl;
            cout << "calc_data_for_heuristic(lit): " << calc_data_for_heuristic(lit) << endl;
            cout << "cl: " << final_lits << endl;
            cout << "lit: " << lit << endl;
            assert(false);
        }
        #endif
        elim_calc_need_update.touch(lit.var());
        added_cl_to_var.touch(lit.var());
    }

    return true;
}

void OccSimplifier::check_n_occur() {
    for (size_t i=0; i < solver->nVars(); i++) {
        Lit lit(i, false);
        const uint32_t pos = calc_occ_data(lit);
        if (pos != n_occurs[lit.toInt()]) {
            cout << "for lit: " << lit << endl;
            cout << "pos is: " << pos
            << " n_occurs is:" << n_occurs[lit.toInt()] << endl;
            assert(false);
        }

        const uint32_t neg = calc_occ_data(~lit);
        if (neg != n_occurs[(~lit).toInt()]) {
            cout << "for lit: " << lit << endl;
            cout << "neg is: " << neg
            << " n_occurs is:" << n_occurs[(~lit).toInt()] << endl;
            assert(false);
        }
    }
}

void OccSimplifier::update_varelim_complexity_heap()
{
    num_otf_update_until_now++;
    for(uint32_t var: elim_calc_need_update.get_touched_list()) {
        //No point in updating the score of this var
        if (!can_eliminate_var(var) || !velim_order.in_heap(var)) {
            continue;
        }

        auto prev = var_elim_complexity[var];
        var_elim_complexity[var] = heuristicCalcVarElimScore(var);

        //If different, PUT IT BACK IN, and update the heap
        if (prev != var_elim_complexity[var]) {
            velim_order.update(var);
        }
    }
    elim_calc_need_update.clear();

    #ifdef CHECK_N_OCCUR
    for(uint32_t var = 0; var < solver->nVars(); var++) {
        if (!can_eliminate_var(var) || !velim_order.in_heap(var)) {
            continue;
        }

        auto prev = var_elim_complexity[var];
        var_elim_complexity[var] = heuristicCalcVarElimScore(var);
        if (prev != var_elim_complexity[var]) {
            cout << "prev: " << prev << " now: " << var_elim_complexity[var] << endl;
        }
        assert(prev == var_elim_complexity[var]);
    }
    #endif
}

void OccSimplifier::set_var_as_eliminated(const uint32_t var)
{
    assert(solver->var_data[var].removed == Removed::none);
    solver->var_data[var].removed = Removed::elimed;

    bvestats_global.num_vars_elimed++;
}

void OccSimplifier::create_dummy_elimed_clause(Lit lit, bool is_xor)
{
    lit = solver->map_inter_to_outer(lit);
    verb_print(3, "Eliminating outer var: " << lit << " is_xor: " << is_xor);
    elimed_cls_lits.push_back(lit);
    elimed_cls.push_back(ElimedClauses(elimed_cls_lits.size()-1, elimed_cls_lits.size(), is_xor));
    elimed_map_built = false;
}

bool OccSimplifier::occ_based_lit_rem(uint32_t var, uint32_t& removed) {
    frat_func_start();
    assert(solver->decision_level() == 0);

    auto* old_limit_to_decrease = limit_to_decrease;
    limit_to_decrease = &occ_based_lit_rem_time_limit;
    removed = 0;
    for(int i = 0; i < 2; i++) {
        Lit lit(var, i);
        *limit_to_decrease -= 1;
        solver->watches[lit].copyTo(poss);

        for(const auto& w: poss) {
            *limit_to_decrease -= 1;
            if (!w.is_clause()) continue;

            const ClOffset offset = w.get_offset();
            Clause* cl = solver->cl_alloc.ptr(offset);
            if (cl->get_removed() || cl->red()) continue;
            assert(!cl->freed());

            if (solver->satisfied(*cl)) {
                unlink_clause(offset, true, true, true);
                continue;
            }

            if (*limit_to_decrease > 0 && try_remove_lit_via_occurrence_simpl(OccurClause(lit, w))) {
                remove_literal(offset, lit, true,
                    solver->frat->enabled() ? &occ_vivif_hints : nullptr);
                if (!solver->okay()) goto end;
                removed++;
            }
        }
    }

    end:
    limit_to_decrease = old_limit_to_decrease;
    frat_func_end();
    return solver->okay();
}

bool OccSimplifier::all_occ_based_lit_rem()
{
    assert(solver->okay());
    assert(solver->prop_at_head());

    double my_time = cpu_time();
    auto* old_limit_to_decrease = limit_to_decrease;
    limit_to_decrease = &occ_based_lit_rem_time_limit;

    //Order them for removal
    vector<uint32_t> vars;
    for(uint32_t v = 0; v < solver->nVars(); v++) {
        if (solver->var_data[v].removed == Removed::none &&
            solver->value(v) == l_Undef)
        {
            vars.push_back(v);
        }
    }
    std::sort(vars.begin(), vars.end(), OrderByDecreasingIncidence(n_occurs));

    //Try to remove
    uint32_t removed_all = 0;
    for(const auto& v: vars) {
        uint32_t all = n_occurs[Lit(v, false).toInt()] + n_occurs[Lit(v, true).toInt()];
        if (all == 0) continue;
        uint32_t removed = 0;
        if (!occ_based_lit_rem(v, removed)) goto end;
        removed_all += removed;
    }

    if (!sub_str_with_added_long_and_bin(false)) goto end;

    end:
    solver->clean_occur_from_removed_clauses_only_smudged();
    free_clauses_to_free();

    if (solver->okay()) {
        assert(solver->prop_at_head());
        solver->check_implicit_propagated();
    }

    double time_used = cpu_time() - my_time;
    verb_print(1, "[occ-lit-rem] Occ Lit Rem: " << removed_all
        << solver->conf.print_times(time_used));
    if (solver->sql_stats) {
        solver->sql_stats->time_passed_min(
            solver
            , "occ based lit rem"
            , time_used
        );
    }
    limit_to_decrease = old_limit_to_decrease;

    return solver->okay();
}

int32_t OccSimplifier::true_unit_id(const vector<Lit>& lits) const
{
    for(const Lit l: lits) if (solver->value(l) == l_True) return solver->unit_cl_IDs[l.var()];
    return 0;
}

//Not at the end of the round, like the others: read from the end, a resolvent that is gone by then
//would come back too late
void OccSimplifier::weaken_with_resolvents(const size_t first_elimed)
{
    std::sort(resolvent_of.begin(), resolvent_of.end());
    for(size_t i = first_elimed; i < newly_elimed_cls_IDs.size(); i++) {
        int32_t& id = newly_elimed_cls_IDs[i];
        *solver->frat << weakencl << id << fratchain;
        for(auto it = std::lower_bound(resolvent_of.begin(), resolvent_of.end(), std::make_pair(id, 0));
            it != resolvent_of.end() && it->first == id; ++it) *solver->frat << it->second;
        *solver->frat << fin;
        id = 0;
    }
}

bool OccSimplifier::maybe_eliminate(const uint32_t var)
{
    assert(solver->ok);
    assert(solver->prop_at_head());

    bvestats.testedToElimVars++;
    const Lit lit = Lit(var, false);

    //NOTE this is **TIED TO** the forward subsumption during eliminate
    //     if this is NOT on, but the FRW subsumption is ON, then
    //     the E part of Arjun is working terribly!!
    if (solver->conf.varelim_check_resolvent_subs &&
        !solver->var_data[var].occ_simp_tried &&
        (n_occurs[lit.toInt()] + n_occurs[(~lit).toInt()] < 20))
    {
        solver->var_data[var].occ_simp_tried = 1;
        uint32_t rem = 0;
        occ_based_lit_rem(var, rem);
    }

    if (solver->value(var) != l_Undef || !solver->okay()) return false;
    if (!test_elim_and_fill_resolvents(var) || *limit_to_decrease < 0) return false;  //didn't eliminate :( }
    bvestats.triedToElimVars++;

    print_var_eliminate_stat(lit);

    //Remove clauses
    const bool log_resolvents = solver->frat->enabled() && solver->frat->del_reasons_enabled();
    const size_t first_elimed = newly_elimed_cls_IDs.size();
    create_dummy_elimed_clause(lit);
    rem_cls_from_watch_due_to_varelim(lit);
    rem_cls_from_watch_due_to_varelim(~lit);

    //Add resolvents
    resolvent_of.clear();
    while(!resolvents.empty()) {
        const auto parents = resolvents.back_hints();
        const int32_t satisfied = log_resolvents ? true_unit_id(resolvents.back_lits()) : 0;
        const int32_t last_id = solver->clause_id;
        const bool ok = add_varelim_resolvent(resolvents.back_lits(), resolvents.back_stats(), parents);
        if (log_resolvents) {
            const int32_t id = satisfied ? satisfied : last_id + 1;
            resolvent_of.push_back({parents.first, id});
            resolvent_of.push_back({parents.second, id});
        }
        if (!ok) break;
        resolvents.pop();
    }
    if (log_resolvents) weaken_with_resolvents(first_elimed);
    set_var_as_eliminated(var);

    return true; //eliminated!
}

//The hot loops of BVE. They write through local pointers: re-reading dummy's right after
//writing seen is mispredicted on some CPUs, depending on code address
uint32_t OccSimplifier::add_pos_lits_to_resolvent_and_seen(
    const Watched& ps
    , const Lit pos_lit
) {
    if (ps.is_bin()) {
        *limit_to_decrease -= 1;
        assert(ps.lit2() != pos_lit);
        if (resolvent.empty()) resolvent.resize(1);
        seen[ps.lit2().toInt()] = 1;
        resolvent[0] = ps.lit2();
        return 1;
    }
    if (!ps.is_clause()) return 0;

    const Clause& cl = *solver->cl_alloc.ptr(ps.get_offset());
    *limit_to_decrease -= (long)cl.size()/2;
    if (resolvent.size() < cl.size()) resolvent.resize(cl.size());
    Lit* const start = resolvent.data();
    Lit* out = start;
    uint32_t* const s = seen.data();
    for (const Lit lit : cl) {
        if (lit != pos_lit) {
            s[lit.toInt()] = 1;
            *out++ = lit;
        }
    }
    return out - start;
}

bool OccSimplifier::add_neg_lits_to_resolvent_and_seen(
    const Watched& qs
    , const Lit pos_lit
    , uint32_t& size
) {
    uint32_t* const s = seen.data();
    if (qs.is_bin()) {
        *limit_to_decrease -= 1;
        assert(qs.lit2() != ~pos_lit);

        if (s[(~qs.lit2()).toInt()]) return true;
        if (!s[qs.lit2().toInt()]) {
            if (resolvent.size() <= size) resolvent.resize(size+1);
            resolvent[size++] = qs.lit2();
            s[qs.lit2().toInt()] = 1;
        }
        return false;
    }
    if (!qs.is_clause()) return false;

    const Clause& cl = *solver->cl_alloc.ptr(qs.get_offset());
    *limit_to_decrease -= (long)cl.size()/2;
    if (resolvent.size() < size + cl.size()) resolvent.resize(size + cl.size());
    Lit* const start = resolvent.data();
    Lit* out = start + size;
    bool tautological = false;
    for (const Lit lit: cl) {
        if (lit == ~pos_lit) continue;
        if (s[(~lit).toInt()]) { tautological = true; break; }
        if (!s[lit.toInt()]) {
            s[lit.toInt()] = 1;
            *out++ = lit;
        }
    }
    size = out - start;
    return tautological;
}

//The resolvent is in dummy, unless it is tautological
bool OccSimplifier::resolve_clauses(
    const Watched& ps
    , const Watched& qs
    , const Lit pos_lit
) {
    //If clause has already been freed, skip
    if (ps.is_clause()) {
        Clause* cl = solver->cl_alloc.ptr(ps.get_offset());
        if (cl->freed()) return true;
    }
    if (qs.is_clause()) {
        Clause* cl = solver->cl_alloc.ptr(qs.get_offset());
        if (cl->freed()) return true;
    }

    uint32_t size = add_pos_lits_to_resolvent_and_seen(ps, pos_lit);
    const bool tautological = add_neg_lits_to_resolvent_and_seen(qs, pos_lit, size);

    *limit_to_decrease -= (long)size/2 + 1;
    const Lit* const lits = resolvent.data();
    uint32_t* const s = seen.data();
    for (uint32_t i = 0; i < size; i++) s[lits[i].toInt()] = 0;
    if (!tautological) dummy.assign(lits, lits + size);

    return tautological;
}

uint32_t OccSimplifier::calc_data_for_heuristic(const Lit lit)
{
    watch_subarray_const ws_list = solver->watches[lit];
    *limit_to_decrease -= (long)ws_list.size()*3 + 100;

    uint32_t ret = 0;
    for (const auto& ws: ws_list) {
        if (solver->redundant(ws)) continue;
        if (ws.is_bin()) { ret++; continue; }
        assert(ws.is_clause());
        const Clause* cl = solver->cl_alloc.ptr(ws.get_offset());
        if (!cl->get_removed()) {
            assert(!cl->freed() && "Inside occur, so cannot be freed");
            ret++;
        }
    }
    return ret;
}

uint32_t OccSimplifier::calc_occ_data(const Lit lit)
{
    uint32_t ret = 0;
    for (const auto& ws: solver->watches[lit]) {
        if (solver->redundant(ws)) continue;
        if (ws.is_bin()) { ret++; continue; }
        assert(ws.is_clause());
        const Clause* cl = solver->cl_alloc.ptr(ws.get_offset());
        if (!cl->get_removed()) {
            assert(!cl->freed() && "Inside occur, so cannot be freed");
            ret++;
        }
    }
    return ret;
}

bool OccSimplifier::check_empty_resolvent(Lit lit)
{
    //Take the smaller of the two
    if (solver->watches[~lit].size() < solver->watches[lit].size())
        lit = ~lit;

    int num_bits_set = check_empty_resolvent_action(
        lit
        , ResolvCount::set
        , 0
    );

    int num_resolvents = numeric_limits<int>::max();

    //Can only count if the POS was small enough
    //otherwise 'seen' cannot properly store the data
    if (num_bits_set < 16) {
        num_resolvents = check_empty_resolvent_action(
            ~lit
            , ResolvCount::count
            , num_bits_set
        );
    }

    //Clear the 'seen' array
    check_empty_resolvent_action(
        lit
        , ResolvCount::unset
        , 0
    );

    //Okay, this would be great
    return (num_resolvents == 0);
}


int OccSimplifier::check_empty_resolvent_action(
    const Lit lit
    , const ResolvCount action
    , const int otherSize
) {
    uint16_t at = 1;
    int count = 0;
    int numCls = 0;

    watch_subarray_const watch_list = solver->watches[lit];
    *limit_to_decrease -= (long)watch_list.size()*2;
    for (const Watched& ws: watch_list) {
        if (numCls >= 16 &&
            (action == ResolvCount::set || action == ResolvCount::unset))
        {
            break;
        }

        if (count > 0 && action == ResolvCount::count) break;

        //Handle binary
        if (ws.is_bin()){
            //Only count irred
            if (!ws.red()) {
                *limit_to_decrease -= 4;
                switch(action) {
                    case ResolvCount::set:
                        seen[ws.lit2().toInt()] |= at;
                        break;

                    case ResolvCount::unset:
                        seen[ws.lit2().toInt()] = 0;
                        break;

                    case ResolvCount::count:
                        int num = __builtin_popcountll(seen[(~ws.lit2()).toInt()]);
                        assert(num <= otherSize);
                        count += otherSize - num;
                        break;
                }

                //this "if" is only here to avoid undefined shift-up error by
                //clang sanitizer
                if (action == ResolvCount::set && numCls < 15) {
                    at = at << 1U;
                }
                numCls++;
            }
            continue;
        }

        if (ws.is_clause()) {
            const Clause* cl = solver->cl_alloc.ptr(ws.get_offset());
            if (cl->get_removed()) continue;
            assert(!cl->freed() && "If in occur then it cannot be freed");

            //Only irred is of relevance
            if (!cl->red()) {
                *limit_to_decrease -= (long)cl->size()*2;
                uint32_t tmp = 0;
                for(const Lit l: *cl) {

                    //Ignore orig
                    if (l == lit) continue;

                    switch (action) {
                        case ResolvCount::set:
                            seen[l.toInt()] |= at;
                            break;

                        case ResolvCount::unset:
                            seen[l.toInt()] = 0;
                            break;

                        case ResolvCount::count:
                            tmp |= seen[(~l).toInt()];
                            break;
                    }
                }
                //this "if" is only here to avoid undefined shift-up error by
                //clang sanitizer
                if (action == ResolvCount::set && numCls < 15) {
                    at = at << 1U;
                }
                numCls++;

                //Count using tmp
                if (action == ResolvCount::count) {
                    int num = __builtin_popcountll(tmp);
                    assert(num <= otherSize);
                    count += otherSize - num;
                }
            }

            continue;
        }

        //Only these types are possible
        assert(false);
    }

    switch(action) {
        case ResolvCount::count:
            return count;

        case ResolvCount::set:
            return numCls;

        case ResolvCount::unset:
            return 0;
    }
    release_assert(false);
    exit(EXIT_FAILURE);
}

// CaDiCaL's compute_elim_score(): the sum term breaks product ties (1x10 and
// 2x5 both give 10, but sums 11 vs 7), and pure literals get a negative score
// so they are always tried first.
int64_t OccSimplifier::heuristicCalcVarElimScore(const uint32_t var)
{
    const Lit lit(var, false);
    #ifdef CHECK_N_OCCUR
    const uint32_t check_pos = calc_data_for_heuristic(lit);
    if (check_pos != n_occurs[lit.toInt()]) {
        cout << "for lit: " << lit << endl;
        cout << "pos is: " << check_pos
        << " n_occurs is:" << n_occurs[lit.toInt()] << endl;
        assert(false);
    }

    const uint32_t check_neg = calc_data_for_heuristic(~lit);
    if (check_neg != n_occurs[(~lit).toInt()]) {
        cout << "for lit: " << lit << endl;
        cout << "neg is: " << check_neg
        << " n_occurs is:" << n_occurs[(~lit).toInt()] << endl;
        assert(false);
    }
    #endif

    const int64_t pos = n_occurs[lit.toInt()];
    const int64_t neg = n_occurs[(~lit).toInt()];
    if (pos == 0) return -neg;
    if (neg == 0) return -pos;
    return (int64_t)solver->conf.varelim_score_prod * pos * neg
        + (int64_t)solver->conf.varelim_score_sum * (pos + neg);
}

// CaDiCaL's increase_elimination_bound(): doubling ramp, and every active
// variable becomes a candidate again at the new bound.
void OccSimplifier::increase_elim_bound()
{
    if (grow == 0) grow = 1;
    else grow *= 2;
    grow = std::min<uint32_t>(grow, solver->conf.min_bva_gain);
    for(auto& v: solver->var_data) v.elim_cand = 1;
    verb_print(1, "[occ-bve] new elimination bound " << grow);
}

void OccSimplifier::order_vars_for_elim()
{
    velim_order.clear();
    var_elim_complexity.clear();
    var_elim_complexity.resize(solver->nVars(), 0);
    elim_calc_need_update.clear();

    //Go through all vars
    for (
        size_t var = 0
        ; var < solver->nVars() && *limit_to_decrease > 0
        ; var++
    ) {
        bve_why.sched_considered++;
        if (!can_eliminate_var(var)) { bve_why.sched_cannot_elim++; continue; }
        //CaDiCaL only schedules variables that occurred in an irredundant
        //clause removed or shrunk since we last tried them
        if (solver->conf.varelim_sched_only_touched
            && !solver->var_data[var].elim_cand
        ) { bve_why.sched_no_elim_cand++; continue; }

        bve_why.sched_added++;
        *limit_to_decrease -= 50;
        assert(!velim_order.in_heap(var));
        var_elim_complexity[var] = heuristicCalcVarElimScore(var);
        velim_order.insert(var);
    }
    assert(velim_order.heap_property());
}

void OccSimplifier::check_elimed_vars_are_unassigned() const
{
    for (size_t i = 0; i < solver->nVarsOuter(); i++) {
        if (solver->var_data[i].removed == Removed::elimed) {
            assert(solver->value(i) == l_Undef);
        }
    }
}

void OccSimplifier::check_elimed_vars_are_unassignedAndStats() const
{
    assert(solver->ok);
    int64_t checkNumElimed = 0;
    for (size_t i = 0; i < solver->nVarsOuter(); i++) {
        if (solver->var_data[i].removed == Removed::elimed) {
            checkNumElimed++;
            assert(solver->value(i) == l_Undef);
        }
    }
    if (bvestats_global.num_vars_elimed != checkNumElimed) {
        std::cerr
        << "ERROR: global_stats.num_vars_elimed is "<<
        bvestats_global.num_vars_elimed
        << " but checkNumElimed is: " << checkNumElimed
        << endl;

        assert(false);
    }
}

size_t OccSimplifier::mem_used() const
{
    size_t b = 0;
    b += dummy.capacity()*sizeof(Lit);
    b += added_long_cl.capacity()*sizeof(ClOffset);
    b += sub_str->mem_used();
    b += elimed_cls.capacity()*sizeof(ElimedClauses);
    b += elimed_cls_lits.capacity()*sizeof(Lit);
    b += blk_var_to_cls.size()*sizeof(uint32_t);
    b += velim_order.mem_used();
    b += var_elim_complexity.capacity()*sizeof(int)*2;
    b += elim_calc_need_update.mem_used();
    b += clauses.capacity()*sizeof(ClOffset);
    b += sampling_vars_occsimp.capacity();

    return b;
}

void OccSimplifier::link_in_clause(Clause& cl)
{
    assert(!cl.stats.marked_clause);
    assert(cl.size() > 2);
    ClOffset offset = solver->cl_alloc.get_offset(&cl);
    cl.recalc_abst_if_needed();
    if (!cl.red()) {
        for(const Lit l: cl){
            n_occurs[l.toInt()]++;
            added_cl_to_var.touch(l.var());
        }
    }
    assert(cl.stats.marked_clause == 0 && "marks must always be zero at linkin");

    std::sort(cl.begin(), cl.end());
    for (const Lit lit: cl) {
        watch_subarray ws = solver->watches[lit];
        ws.push(Watched(offset, cl.abst));
    }
    cl.set_occur_linked(true);
}

double OccSimplifier::Stats::total_time(OccSimplifier* occs) const
{
    return link_in_time + varElimTime + xorTime + triresolveTime
        + finalCleanupTime
        + occs->sub_str->get_stats().subsumeTime
        + occs->sub_str->get_stats().strengthenTime
        + occs->bvestats_global.timeUsed;
}

void OccSimplifier::Stats::clear()
{
    *this = Stats{};
}

OccSimplifier::Stats& OccSimplifier::Stats::operator+=(const Stats& other)
{
    num_calls += other.num_calls;

    //Time
    link_in_time += other.link_in_time;
    varElimTime += other.varElimTime;
    xorTime += other.xorTime;
    triresolveTime += other.triresolveTime;
    finalCleanupTime += other.finalCleanupTime;
    zeroDepthAssings += other.zeroDepthAssings;
    ternary_added_tri += other.ternary_added_tri;
    ternary_added_bin += other.ternary_added_bin;

    return *this;
}

BVEStats& BVEStats::operator+=(const BVEStats& other)
{
    num_vars_elimed += other.num_vars_elimed;
    varElimTimeOut += other.varElimTimeOut;
    clauses_elimed_long += other.clauses_elimed_long;
    clauses_elimed_bin += other.clauses_elimed_bin;
    clauses_elimed_sumsize += other.clauses_elimed_sumsize;
    testedToElimVars += other.testedToElimVars;
    triedToElimVars += other.triedToElimVars;
    newClauses += other.newClauses;
    gatefind_timeouts += other.gatefind_timeouts;
    irreg_gate_found += other.irreg_gate_found;
    irreg_gate_tried += other.irreg_gate_tried;
    irreg_gate_entered += other.irreg_gate_entered;
    irreg_gate_units += other.irreg_gate_units;
    irreg_gate_units_no_chain += other.irreg_gate_units_no_chain;

    return *this;
}

void OccSimplifier::Stats::print_extra_times(const char* prefix) const
{
    cout << prefix
    << "[occur] link-in T: " << link_in_time
    << " cleanup T: " << finalCleanupTime
    << " overhead T: " << link_in_time+finalCleanupTime
    << endl;
}

void OccSimplifier::Stats::print(const size_t nVars, OccSimplifier* occs) const
{
    cout << occs->solver->conf.prefix << "-------- OccSimplifier STATS ----------" << endl;
    print_stats_line(occs->solver->conf.prefix, "time"
        , total_time(occs)
        , stats_line_percent(varElimTime, total_time(occs))
        , "% var-elim"
    );

    print_stats_line(occs->solver->conf.prefix, "called"
        ,  num_calls
        , float_div(total_time(occs), num_calls)
        , "s per call"
    );

    print_stats_line(occs->solver->conf.prefix, "0-depth assigns"
        , zeroDepthAssings
        , stats_line_percent(zeroDepthAssings, nVars)
        , "% vars"
    );

    cout << occs->solver->conf.prefix << "-------- OccSimplifier STATS END ----------" << endl;
}

Clause* OccSimplifier::full_add_clause(
    const vector<Lit>& tmp_cl,
    vector<Lit>& final_lits,
    ClauseStats* cl_stats,
    bool red,
    const vector<int32_t>* hints)
{
    Clause* new_cl = solver->add_clause_int(
        tmp_cl//Literals in new clause
        , red //Is the new clause redundant?
        , cl_stats
        , false //Should clause be attached if long?
        , &final_lits
        , true, lit_Undef, false, false
        , hints
    );

    //the bin is already attached, so count it even if propagation below
    //finds UNSAT -- n_occurs must match the watchlists at all times
    if (!new_cl && final_lits.size() == 2 && !red) {
        n_occurs[final_lits[0].toInt()]++;
        n_occurs[final_lits[1].toInt()]++;
        added_irred_bin.push_back({final_lits[0], final_lits[1], solver->clause_id});
    }
    if (solver->okay()) {
        solver->ok = solver->propagate_occur<false>(limit_to_decrease);
    }
    if (!solver->okay()) {
        return nullptr;
    }

    if (new_cl) {
        link_in_clause(*new_cl);
        ClOffset offset = solver->cl_alloc.get_offset(new_cl);
        clauses.push_back(offset);
        added_long_cl.push_back(offset);
    }

    return new_cl;
}

bool OccSimplifier::remove_literal(
    ClOffset offset,
    const Lit toRemoveLit,
    bool only_set_is_removed,
    const vector<int32_t>* hints)
{
    Clause& cl = *solver->cl_alloc.ptr(offset);

    *limit_to_decrease -= 5;

    (*solver->frat) << deldelay << cl << fin;
    cl.strengthen(toRemoveLit);
    added_cl_to_var.touch(toRemoveLit.var());
    cl.recalc_abst_if_needed();

    INC_ID(cl);
    (*solver->frat) << add << cl;
    if (solver->frat->enabled() && hints) (*solver->frat) << fratchain << *hints;
    (*solver->frat) << fin << findelay;
    if (!cl.red()) {
        n_occurs[toRemoveLit.toInt()]--;
        elim_calc_need_update.touch(toRemoveLit.var());
        removed_cl_with_var.touch(toRemoveLit.var());
        solver->mark_elim_cand(toRemoveLit);
    }

    //remove_w_cl is O(occ): leave the entry to the lazy removed-clause cleanup
    if (only_set_is_removed && cl.size() == 2) {
        solver->watches.smudge(toRemoveLit);
    } else if (only_set_is_removed && !cl.red()
            && solver->watches[toRemoveLit].size() > solver->conf.occ_relocate_lim) {
        offset = relocate_clause(offset);
        solver->watches.smudge(toRemoveLit);
    } else {
        remove_w_cl(solver->watches[toRemoveLit], offset);
    }
    if (solver->cl_alloc.ptr(offset)->red()) solver->lit_stats.red_lits--;
    else solver->lit_stats.irred_lits--;

    return clean_clause(offset, only_set_is_removed);
}

//Moves the arena: don't hold Clause pointers across this
ClOffset OccSimplifier::relocate_clause(const ClOffset old_off)
{
    const Clause* old = solver->cl_alloc.ptr(old_off);
    assert(!old->red() && !old->get_removed());
    reloc_lits.assign(old->begin(), old->end());
    Clause* cl = solver->cl_alloc.Clause_new(reloc_lits, 0, old->stats.id);
    old = solver->cl_alloc.ptr(old_off);
    memcpy((void*)cl, (void*)old, sizeof(Clause));
    const ClOffset off = solver->cl_alloc.get_offset(cl);

    for (const Lit l: *cl) {
        solver->watches.smudge(l);
        solver->watches[l].push(Watched(off, cl->abst));
    }
    clauses.push_back(off);
    if (cl->stats.marked_clause) added_long_cl.push_back(off);

    Clause* o = solver->cl_alloc.ptr(old_off);
    o->stats.marked_clause = 0;
    o->stats.is_tracked = 0;
    o->set_removed();
    cl_to_free_later.push_back(old_off);
    return off;
}

void OccSimplifier::check_clauses_lits_ordered() const
{
    for (const auto & offset: clauses) {
        Clause* cl = solver->cl_alloc.ptr(offset);
        if (cl->freed() || cl->get_removed()) continue;
        for(uint32_t i = 1; i < cl->size(); i++) {
            if ((*cl)[i-1] >= (*cl)[i]) {
                cout << "ERROR cl: " << *cl << endl;
                assert(false);
            }
        }
    }
}

void OccSimplifier::reverse_blocked_clause_elim() {
    auto orig_trail_size = solver->trail_size();
    if (!setup()) return;
    assert(solver->conf.sampling_vars_set);

    assert(!solver->fast_backw.fast_backw_on);
    sampling_vars_occsimp.clear();
    sampling_vars_occsimp.resize(solver->nVars(), false);
    for(uint32_t outer_var: solver->conf.sampling_vars) {
        outer_var = solver->var_replacer->get_var_replaced_with_outer(outer_var);
        uint32_t int_var = solver->map_outer_to_inter(outer_var);
        if (int_var < solver->nVars()) {
            sampling_vars_occsimp[int_var] = true;
        }
    }
    verb_print(2, "[rev-bce] sampl set: " << solver->conf.sampling_vars.size());

    // Check if all irred clauses containing lit only use sampling vars
    auto all_sampl_neighbors = [&](const Lit check_lit, uint32_t skip_var) -> bool {
        for (const auto& w : solver->watches[check_lit]) {
            if (w.is_bin()) {
                if (w.red()) continue;
                if (!sampling_vars_occsimp[w.lit2().var()]) return false;
            } else if (w.is_clause()) {
                Clause* cl = solver->cl_alloc.ptr(w.get_offset());
                if (cl->get_removed() || cl->freed() || cl->red()) continue;
                for (const auto& l2 : *cl) {
                    if (l2.var() == skip_var) continue;
                    if (!sampling_vars_occsimp[l2.var()]) return false;
                }
            }
        }
        return true;
    };

    uint32_t works = 0;
    for (uint32_t v = 0; v < solver->nVars(); v++) {
        if (sampling_vars_occsimp[v]) continue;
        const Lit lit(v, false);
        if (!all_sampl_neighbors(lit, v) || !all_sampl_neighbors(~lit, v)) continue;

        works++;
        cout << "works for var: " << lit << endl;
        for (const auto& w : solver->watches[lit]) {
            if (w.is_bin() && !w.red()) cout << lit << " " << w.lit2() << endl;
            else if (w.is_clause()) {
                Clause* cl = solver->cl_alloc.ptr(w.get_offset());
                if (!cl->get_removed() && !cl->freed() && !cl->red()) cout << *cl << endl;
            }
        }
        for (const auto& w : solver->watches[~lit]) {
            if (w.is_bin() && !w.red()) cout << ~lit << " " << w.lit2() << endl;
            else if (w.is_clause()) {
                Clause* cl = solver->cl_alloc.ptr(w.get_offset());
                if (!cl->get_removed() && !cl->freed() && !cl->red()) cout << *cl << endl;
            }
        }
        cout << "--" << endl;
    }
    verb_print(1, "[rev-bce] works: " << works);

    finish_up(orig_trail_size);
}
