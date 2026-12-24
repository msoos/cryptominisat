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

#include "varreplacer.h"
#include "constants.h"
#include "frat.h"
#include "solvertypes.h"
#include "varupdatehelper.h"
#include "solver.h"
#include "clausecleaner.h"
#include "time_mem.h"
#include "clauseallocator.h"
#include "sqlstats.h"
#include "sccfinder.h"
#include "watchalgos.h"

#include <iostream>
#include <iomanip>
#include <set>
using std::cout;
using std::endl;
using std::make_tuple;


using namespace CMSat;

//#define REPLACE_STATISTICS
//#define DEBUG_BIN_REPLACER

VarReplacer::VarReplacer(Solver* _solver) :
    solver(_solver)
{
    scc_finder = new SCCFinder(_solver);
    ps_tmp.resize(2);
}

VarReplacer::~VarReplacer()
{
    delete scc_finder;
}

void VarReplacer::new_var(const uint32_t orig_outer)
{
    if (orig_outer == numeric_limits<uint32_t>::max()) {
        table.push_back(Lit(table.size(), false));
    }
}

void VarReplacer::check_no_replaced_var_set() const
{
    for(uint32_t var = 0; var < solver->nVarsOuter(); var++) {
        if (solver->value(var) != l_Undef) {
            if (solver->var_data[var].removed != Removed::none) {
                cout << "ERROR: var " << var + 1 << " has removed: "
                << removed_type_to_string(solver->var_data[var].removed)
                << " but is set to " << solver->value(var) << endl;
                assert(solver->var_data[var].removed == Removed::none);
                exit(-1);
            }
        }
    }
}

void VarReplacer::new_vars(const size_t n)
{
    size_t oldsize = table.size();
    table.insert(table.end(), n, lit_Undef);
    for(size_t i = oldsize; i < table.size(); i++) {
        table[i] = Lit(i, false);
    }
}

void VarReplacer::save_on_var_memory()
{
}

void VarReplacer::update_vars(
    const std::vector< uint32_t >& /*outer_to_inter*/
    , const std::vector< uint32_t >& /*inter_to_outer*/
) {
    //Nothing to do, we keep OUTER in all these data structures
    //hence, it needs no update
}

void VarReplacer::update_vardata( const Lit orig , const Lit replaced_with) {
    uint32_t orig_var = orig.var();
    uint32_t replaced_with_var = replaced_with.var();

    //Not replaced_with, or not replaceable, so skip
    if (orig_var == replaced_with_var
        || solver->var_data[replaced_with_var].removed == Removed::elimed
    ) {
        return;
    }

    //Has already been handled previously, just skip
    if (solver->var_data[orig_var].removed == Removed::replaced) return;

    //Okay, so unset decision, and set the other one decision
    assert(orig_var != replaced_with_var);
    solver->var_data[orig_var].removed = Removed::replaced;
    assert(solver->var_data[replaced_with_var].removed == Removed::none);
    assert(solver->value(replaced_with_var) == l_Undef);
    assert(orig_var <= solver->nVars() && replaced_with_var <= solver->nVars());
}

bool VarReplacer::enqueueDelayedEnqueue() {
    const bool fr = solver->frat->enabled();
    for (auto& [lit0, id] : delayedEnqueue) {
        const Lit lit = get_lit_replaced_with(lit0);
        const int32_t eqbin = (fr && lit != lit0) ? eqbin_for(lit0) : 0;

        if (!solver->ok) {
            //if we are UNSAT, just delete them
            *solver->frat << del << id << lit0 << fin;
            continue;
        }

        if (solver->value(lit) == l_Undef) {
            if (fr) {
                if (lit != lit0) {
                    //re-derive the unit under the replacement
                    const auto nid = ++solver->clause_id;
                    *solver->frat << add << nid << lit
                        << fratchain << eqbin << id << fin;
                    solver->enqueue_registered_unit<false>(lit, nid);
                    *solver->frat << del << id << lit0 << fratchain << nid << eqbin_for(~lit0) << fin;
                } else {
                    //the delayed unit becomes THE unit clause of the var
                    solver->enqueue_registered_unit<false>(lit, id);
                }
            } else {
                solver->enqueue<false>(lit);
            }
        } else if (solver->value(lit) == l_False) {
            *solver->frat << add << ++solver->clause_id;
            if (fr) {
                assert(solver->unit_cl_IDs[lit.var()] != 0);
                *solver->frat << fratchain << solver->unit_cl_IDs[lit.var()];
                if (eqbin != 0) *solver->frat << eqbin;
                *solver->frat << id;
            }
            *solver->frat << fin;
            *solver->frat << del << id << lit0 << fin;
            set_unsat_cl_id(solver->clause_id);
            solver->ok = false;
        } else {
            //it's already set, delete
            *solver->frat << del << id << lit0;
            if (fr) {
                *solver->frat << fratchain << solver->unit_cl_IDs[lit.var()];
                if (eqbin != 0) *solver->frat << eqbin_for(~lit0);
            }
            *solver->frat << fin;
        }
    }
    delayedEnqueue.clear();
    if (!solver->ok) return false;

    solver->ok = solver->propagate<false>().isnullptr();
    return solver->okay();
}

void VarReplacer::attach_delayed_attach() {
    for(Clause* c: delayed_attach_or_free) {
        if (c->size() <= 2) solver->free_cl(c);
        else {
            c->unset_removed();
            solver->attach_clause(*c);
        }
    }
    delayed_attach_or_free.clear();
}

void VarReplacer::update_all_vardata() {
    for (uint32_t var = 0; var < table.size(); var++) {
        const uint32_t orig = solver->map_outer_to_inter(var);
        const Lit orig_lit = Lit(orig, false);

        const uint32_t repl = solver->map_outer_to_inter(table[var].var());
        const Lit repl_lit = Lit(repl, table[var].sign());

        update_vardata(orig_lit, repl_lit);
    }
}

bool VarReplacer::perform_replace() {
    assert(solver->okay());
    checkUnsetSanity();
    frat_func_start();

    //Set up stats
    run_stats.clear();
    run_stats.num_calls = 1;
    const double my_time = cpu_time();
    const size_t orig_trail_size = solver->trail_size();

    if (!solver->clause_cleaner->remove_and_clean_all()) return false;
    DEBUG_ATTACH_MORE_DO(solver->check_all_clause_attached());

    if (solver->frat->enabled()) emit_direct_eqbins();
    update_all_vardata();
    check_no_replaced_var_set();

    run_stats.actuallyReplacedVars = replacedVars -lastReplacedVars;
    lastReplacedVars = replacedVars;

    assert(solver->prop_at_head());
    DEBUG_ATTACH_MORE_DO( solver->check_all_clause_attached());
    DEBUG_IMPLICIT_STATS_DO(solver->check_implicit_stats());

    build_fast_inter_replace_lookup();
    [&] {
        if (!replaceImplicit()) return;
        assert(solver->watches.get_smudged_list().empty());
        assert(delayed_attach_or_free.empty());
        if (!replace_set(solver->long_irred_cls)) return;
        for(auto& lredcls: solver->long_red_cls) if (!replace_set(lredcls)) return;
        replace_bnns();
        solver->clean_occur_from_removed_clauses_only_smudged();
        attach_delayed_attach();

        // XOR
        assert(solver->gmatrices.empty() && "Cannot replace vars inside GJ elim");
        for(auto& gw: solver->gwatches) gw.clear();
        if (!replace_xor_clauses(solver->xorclauses)) return;
        solver->attach_xorclauses();

        //While replacing the clauses
        //we cannot(for implicits) and/or shouldn't (for implicit & long cls) enqueue
        //* We cannot because we are going through a struct and we might change it
        //* We shouldn't because then non-dominators would end up in the 'trail'
        if (!enqueueDelayedEnqueue()) return;

    }();

    delayed_attach_or_free.clear();
    destroy_fast_inter_replace_lookup();
    assert(solver->prop_at_head() || !solver->ok);

    //Update stats
    const double time_used = cpu_time() - my_time;
    run_stats.zero_depth_assigns += solver->trail_size() - orig_trail_size;
    run_stats.cpu_time = time_used;
    global_stats += run_stats;
    if (solver->conf.verbosity) {
        if (solver->conf.verbosity  >= 3)
            run_stats.print(solver->nVarsOuter(), solver->conf.prefix);
        else
            run_stats.print_short(solver);
    }
    if (solver->sql_stats) {
        solver->sql_stats->time_passed_min(
            solver
            , "vrep"
            , time_used
        );
    }
    frat_func_end();

    if (solver->okay()) {
        DEBUG_ATTACH_MORE_DO(solver->check_wrong_attach());
        DEBUG_ATTACH_MORE_DO(solver->check_all_clause_attached());
        DEBUG_IMPLICIT_STATS_DO(solver->check_stats());
        checkUnsetSanity();
    }
    delete_frat_cls();

    return solver->okay();
}

//For every var newly replaced this round, emit direct bins (~v | r) and
//(v | ~r) with propagation-derived hints. Runs while clauses are unchanged.
void VarReplacer::emit_direct_eqbins()
{
    eqbin_ids.assign(solver->nVars(), {0, 0});
    for(uint32_t v = 0; v < solver->nVars(); v++) {
        if (solver->var_data[v].removed != Removed::none) continue;
        const Lit l(v, false);
        const Lit r = get_lit_replaced_with(l);
        if (r == l) continue;
        const int32_t id_a = ++solver->clause_id;
        solver->emit_bin_by_prop(id_a, ~l, r);
        const int32_t id_b = ++solver->clause_id;
        solver->emit_bin_by_prop(id_b, l, ~r);
        eqbin_ids[v] = {id_a, id_b};
        bins_for_frat.push_back(std::tuple<int32_t, Lit, Lit>{id_a, ~l, r});
        bins_for_frat.push_back(std::tuple<int32_t, Lit, Lit>{id_b, l, ~r});
    }
}

void VarReplacer::delete_frat_cls()
{
    if (!solver->frat->incremental()) // for incremental we need to keep the reason for equivalences
      for(const auto& f: bins_for_frat) {
	  *solver->frat << del << eqcl << std::get<0>(f) << std::get<1>(f) << std::get<2>(f) << fin;
      }
    bins_for_frat.clear();
    eqbin_ids.clear();
}

// Returns FALSE if the XOR needs to be removed
bool VarReplacer::replace_one_xor_clause(Xor& x) {
    frat_func_start();
    del_xor_reason(x);
    bool go_again = true;
    while(go_again) {
        go_again = false;
        for(uint32_t i = 0; i < x.size(); i++) {
            uint32_t& v = x[i];
            uint32_t origv = v;
            assert(v < solver->nVars());
            Lit l = Lit(v, false);
            if (get_lit_replaced_with_fast(l) != l) {
                run_stats.replaced_lits++;
                Xor* old_x = nullptr;
                if (solver->frat->enabled()) old_x = new Xor(x);
                const Lit l2 = get_lit_replaced_with_fast(l);
                x.rhs ^= l2.sign();
                v = l2.var();
                // Notice, below invalidates v, pointers, etc.
                /* std::sort(x.vars.begin(), x.vars.end()); */
                /* x.vars.erase(std::unique(x.vars.begin(), x.vars.end() ), x.vars.end()); */

                if (solver->frat->enabled()) {
                    // TODO this "old_x" is a VERY inefficient way of doing this
                    //      and so is this binary XOR reconstruction
                    vector<Lit> bin(2);
                    bin[0] = Lit(origv, false); bin[1] = l2 ^ true;
                    const auto id1 = ++solver->clause_id;
                    *solver->frat << add << id1 << bin
                        << fratchain << eqbin_ids[origv].second << fin;
                    const auto id2 = ++solver->clause_id;
                    bin[0] ^= true; bin[1] ^= true;
                    *solver->frat << add << id2 << bin
                        << fratchain << eqbin_ids[origv].first << fin;
                    const auto bin_XID = ++solver->clauseXID;
                    //     Yes, "1 2 0"  && "-1 -2 0" is the same as "x 1 2 0"
                    // And Yes, "1 -2 0" && "-1  2 0" is the same as "x 1 -2 0"
                    *solver->frat << implyxfromcls << bin_XID << bin << fratchain << id1 << id2 << fin;
                    INC_XID(x);
                    *solver->frat << addx << x << fratchain << old_x->xid << bin_XID << fin;
                    *solver->frat << delx << *old_x << fin;
                    delete old_x;
                    *solver->frat << delx << bin_XID << bin << fin;
                    *solver->frat << del << redcl << id2 << bin << fin;
                    bin[0] ^= true; bin[1] ^= true;
                    *solver->frat << del << redcl << id1 << bin << fin;
                }
                go_again = true;
                break;
            }
        }
    }

    solver->clean_xor_vars_no_prop(x);
    switch (x.size()) {
        case 0:
            if (x.rhs == true && solver->okay()) {
                *solver->frat << implyclfromx << ++solver->clause_id << fratchain << x.xid << fin;
                set_unsat_cl_id(solver->clause_id);
                solver->ok = false;
            }
            frat_func_end_with("zero-len");
            return false;
            break;
        case 1: {
            Lit l(x[0], !x.rhs);
            const auto ID = ++solver->clause_id;
            *solver->frat << implyclfromx << ID << l << fratchain << x.xid << fin;
            delayedEnqueue.push_back(make_tuple(l, ID));
            frat_func_end_with("1-len");
            return false;
            break;
        }
        default:
            frat_func_end_with("mult-len (2+)");
            return true;
            break;
    }
}

bool VarReplacer::replace_xor_clauses(vector<Xor>& xors) {
    uint32_t j = 0;
    for(uint32_t i = 0; i < xors.size(); i++) {
        Xor& x = xors[i];
        if (replace_one_xor_clause(x)) xors[j++] = xors[i];
        else {
            if (x.xid != 0) *solver->frat << delx << x << fin;
            del_xor_reason(x);
        }
    }
    xors.resize(j);
    return solver->okay();
}

inline void VarReplacer::updateBin(
    Watched* i
    , Watched*& j
    , const Lit orig_lit1
    , const Lit orig_lit2
    , Lit lit1
    , Lit lit2
) {
    bool remove = false;

    //Two lits are the same in BIN
    if (lit1 == lit2) {
        //We see this binary from both watchlists. Derive&enqueue the unit only
        //from the same direction that deletes the binary below -- otherwise the
        //2nd derivation's hint would point to an already-deleted clause.
        if (orig_lit1 < orig_lit2) {
            *solver->frat << add << ++solver->clause_id << lit2;
            if (solver->frat->enabled()) {
                *solver->frat << fratchain;
                if (lit1 != orig_lit1) *solver->frat << eqbin_for(orig_lit1);
                if (lit2 != orig_lit2) *solver->frat << eqbin_for(orig_lit2);
                *solver->frat << i->get_id();
            }
            *solver->frat << fin;
            delayedEnqueue.emplace_back(lit2, solver->clause_id);
        }
        remove = true;
    }

    //Tautology
    if (lit1 == ~lit2) remove = true;
    if (remove) {
        impl_tmp_stats.remove(*i);
        if (!i->red()) {
            solver->mark_elim_cand(lit1);
            solver->mark_elim_cand(lit2);
        }

        //Drat -- Delete only once
        if (orig_lit1 < orig_lit2) {
            (*solver->frat) << del << (i->red() ? redcl : irredcl) << i->get_id() << orig_lit1 << orig_lit2;
            if (solver->frat->enabled()) {
                *solver->frat << fratchain;
                if (lit1 == lit2) *solver->frat << solver->clause_id;
                if (lit1 != orig_lit1) *solver->frat << eqbin_for(~orig_lit1);
                if (lit2 != orig_lit2) *solver->frat << eqbin_for(~orig_lit2);
            }
            *solver->frat << fin;
        }

        return;
    }

    if (lit1 != orig_lit1 || lit2 != orig_lit2) {
        if (!i->red()) {
            solver->mark_elim_cand(lit1);
            solver->mark_elim_cand(lit2);
        }
    }

    if (//Changed
        (lit1 != orig_lit1 || lit2 != orig_lit2)
        //Delete&attach only once
        && (orig_lit1 < orig_lit2)
    ) {
        //WARNING TODO beware, this make post-FRAT parsing for ML fail.
        //we need a better mechanism than reloc, or we need to teach the tool reloc
        const int32_t orig_ID = i->get_id();
        const int32_t ID = ++solver->clause_id;
        *solver->frat<< add << ID << lit1 << lit2;
        if (solver->frat->enabled()) {
            *solver->frat << fratchain;
            if (lit1 != orig_lit1) *solver->frat << eqbin_for(orig_lit1);
            if (lit2 != orig_lit2) *solver->frat << eqbin_for(orig_lit2);
            *solver->frat << orig_ID;
        }
        *solver->frat << fin;
        *solver->frat<< del << (i->red() ? redcl : irredcl) << i->get_id() << orig_lit1 << orig_lit2;
        if (solver->frat->enabled()) {
            *solver->frat << fratchain;
            if (lit1 != orig_lit1) *solver->frat << eqbin_for(~orig_lit1);
            if (lit2 != orig_lit2) *solver->frat << eqbin_for(~orig_lit2);
            *solver->frat << ID;
        }
        *solver->frat << fin;
        Watched* i2 = findWatchedOfBinMaybe(solver->watches, orig_lit2, orig_lit1, i->red(), orig_ID);
        if (i2) i2->set_ID(ID);
        else find_watched_of_bin(solver->watches, lit2, orig_lit1, i->red(), orig_ID).set_ID(ID);
        i->set_ID(ID);
    }

    if (lit1 != orig_lit1) {
        solver->watches[lit1].push(*i);
    } else {
        *j++ = *i;
    }
}

void VarReplacer::updateStatsFromImplStats()
{
    assert(impl_tmp_stats.removed_red_bin % 2 == 0);
    solver->bin_tri.red_bins -= impl_tmp_stats.removed_red_bin/2;

    assert(impl_tmp_stats.removed_irred_bin % 2 == 0);
    solver->bin_tri.irred_bins -= impl_tmp_stats.removed_irred_bin/2;

    #ifdef DEBUG_IMPLICIT_STATS
    solver->check_implicit_stats();
    #endif

    run_stats.removedBinClauses += impl_tmp_stats.removed_red_bin/2 + impl_tmp_stats.removed_irred_bin/2;

    impl_tmp_stats.clear();
}

bool VarReplacer::replaceImplicit()
{
    impl_tmp_stats.clear();
    delayedEnqueue.clear();
    delayed_attach_bin.clear();
    assert(solver->watches.get_smudged_list().empty());

    for(size_t i = 0; i < solver->nVars()*2; i++) {
        const Lit lit = Lit::toLit(i);
        if (get_lit_replaced_with_fast(lit) != lit) {
            solver->watches.smudge(lit);
        }
    }

    for(size_t at = 0; at < solver->watches.get_smudged_list().size(); at++) {
        const Lit orig_lit1 = solver->watches.get_smudged_list()[at];
        watch_subarray ws = solver->watches[orig_lit1];

        Watched* i = ws.begin();
        Watched* j = i;
        for (Watched *end2 = ws.end(); i != end2; i++) {
            //Don't bother non-bin
            if (!i->is_bin()) {
                *j++ = *i;
                continue;
            }
            run_stats.bogoprops += 1;

            const Lit orig_lit2 = i->lit2();
            assert(solver->value(orig_lit1) == l_Undef);
            assert(solver->value(orig_lit2) == l_Undef);
            assert(orig_lit1.var() != orig_lit2.var());

            //Update main lit
            Lit lit1 = orig_lit1;
            if (get_lit_replaced_with_fast(lit1) != lit1) {
                lit1 = get_lit_replaced_with_fast(lit1);
                run_stats.replaced_lits++;
                solver->watches.smudge(orig_lit2);
            }

            //Update lit2
            Lit lit2 = orig_lit2;
            if (get_lit_replaced_with_fast(lit2) != lit2) {
                lit2 = get_lit_replaced_with_fast(lit2);
                i->setLit2(lit2);
                run_stats.replaced_lits++;
            }

            assert(i->is_bin());
            updateBin(i, j, orig_lit1, orig_lit2, lit1, lit2);
        }
        ws.shrink_(i-j);
    }

    for(const BinaryClause& bincl : delayed_attach_bin) {
        solver->attach_bin_clause(
            bincl.get_lit1(), bincl.get_lit2(), bincl.is_red(), bincl.get_id());
    }
    delayed_attach_bin.clear();


    updateStatsFromImplStats();
    solver->watches.clear_smudged();

    return solver->okay();
}


void VarReplacer::replace_bnn_lit(Lit& l, uint32_t idx, bool& changed)
{
    removeWBNN(solver->watches, l, idx);
    removeWBNN(solver->watches, ~l, idx);
    changed = true;
    l = get_lit_replaced_with_fast(l);
    run_stats.replaced_lits++;
}

bool VarReplacer::replace_bnns() {
    assert(!solver->frat->something_delayed());
    for (uint32_t idx = 0; idx < solver->bnns.size(); idx++) {
        BNN* bnn = solver->bnns[idx];
        if (bnn == nullptr) {
            continue;
        }
        assert(!bnn->isRemoved);
        run_stats.bogoprops += 3;

        bool changed = false;

        for (Lit& l: *bnn) {
            if (isReplaced_fast(l)) {
                replace_bnn_lit(l, idx, changed);
                solver->watches[l].push(Watched(idx, WatchType::watch_bnn_t, bnn_pos_t));
                solver->watches[~l].push(Watched(idx, WatchType::watch_bnn_t, bnn_neg_t));
            }
        }
        if (!bnn->set) {
            if (isReplaced_fast(bnn->out)) {
                replace_bnn_lit(bnn->out, idx, changed);
                solver->watches[bnn->out].push(
                    Watched(idx, WatchType::watch_bnn_t, bnn_out_t));
                solver->watches[~bnn->out].push(
                    Watched(idx, WatchType::watch_bnn_t, bnn_out_t));
            }
        }

        if (changed) {
            // TODO fix up BNN: p + ~p
        }

    }

    assert(solver->okay() && "Beware, we don't check return value of this function");
    return solver->okay();
}

bool VarReplacer::replace_set(vector<ClOffset>& cs) {
    frat_func_start();
    assert(!solver->frat->something_delayed());
    auto i = cs.begin();
    auto j = i;
    for (auto end = cs.end(); i != end; ++i) {
        run_stats.bogoprops += 3;
        assert(!solver->frat->something_delayed());

        //Finish up if UNSAT
        if (!solver->ok) {
            *j++ = *i;
            continue;
        }

        Clause& c = *solver->cl_alloc.ptr(*i);
        assert(!c.get_removed());
        assert(c.size() > 2);

        bool changed = false;
        (*solver->frat) << deldelay << c << fin;

        const Lit orig_lit1 = c[0];
        const Lit orig_lit2 = c[1];

        tmp_upd_eqbins.clear();
        tmp_upd_eqbins_back.clear();
        for (Lit& l: c) {
            if (isReplaced_fast(l)) {
                changed = true;
                if (solver->frat->enabled()) {
                    tmp_upd_eqbins.push_back(eqbin_for(l));
                    tmp_upd_eqbins_back.push_back(eqbin_for(~l));
                }
                l = get_lit_replaced_with_fast(l);
                run_stats.replaced_lits++;
            }
        }

        if (changed && handleUpdatedClause(c, orig_lit1, orig_lit2)) {
            run_stats.removedLongClauses++;
            if (!solver->ok) {
                //if it became UNSAT, then don't delete.
                *j++ = *i;
            }
        } else {
            *j++ = *i;
            solver->frat->forget_delay();
        }

    }
    cs.resize(cs.size() - (i-j));
    assert(!solver->frat->something_delayed());

    frat_func_end();
    return solver->okay();
}

Lit* my_lit_find(Clause& cl, const Lit lit)
{
    for(Lit* a = cl.begin(); a != cl.end(); a++) {
        if (*a == lit)
            return a;
    }
    return nullptr;
}

/**
@returns TRUE if needs removal
*/
bool VarReplacer::handleUpdatedClause(
    Clause& c
    , const Lit orig_lit1
    , const Lit orig_lit2
) {
    assert(!c.get_removed());
    const int32_t orig_id = c.stats.id;
    solver->chain.clear();
    bool satisfied = false;
    std::sort(c.begin(), c.end());
    Lit p;
    uint32_t i, j;
    const uint32_t orig_size = c.size();
    for (i = j = 0, p = lit_Undef; i != orig_size; i++) {
        assert(solver->var_data[c[i].var()].removed == Removed::none);
        if (solver->value(c[i]) == l_True || c[i] == ~p) {
            satisfied = true;
            break;
        }
        else if (solver->value(c[i]) != l_False && c[i] != p) {
            c[j++] = p = c[i];
        } else if (solver->frat->enabled() && solver->value(c[i]) == l_False) {
            solver->chain.push_back(solver->unit_cl_IDs[c[i].var()]);
        }
    }
    c.shrink(i - j);
    c.set_strengthened();
    if (!c.red()) for(const Lit l: c) solver->mark_elim_cand(l);

    run_stats.bogoprops += 10;
    if (c.red()) {
        solver->lit_stats.red_lits -= orig_size;
    } else {
        solver->lit_stats.irred_lits -= orig_size;
    }
    delayed_attach_or_free.push_back(&c);

    for (const auto& id: tmp_upd_eqbins_back) solver->frat->delayed_reason(id);
    if (satisfied) {
        if (solver->frat->enabled() && solver->value(c[i]) == l_True)
            solver->frat->delayed_reason(solver->unit_cl_IDs[c[i].var()]);
        (*solver->frat) << findelay;
        c.shrink(c.size()); //needed to make clause cleaner happy
        solver->watches.smudge(orig_lit1);
        solver->watches.smudge(orig_lit2);
        c.set_removed();
        return true;
    }

    INC_ID(c);
    (*solver->frat) << add << c;
    if (solver->frat->enabled()) {
        (*solver->frat) << fratchain << solver->chain << tmp_upd_eqbins << orig_id;
        solver->frat->delayed_reason(c.stats.id);
    }
    (*solver->frat) << fin << findelay;

    run_stats.bogoprops += 3;
    switch(c.size()) {
    case 0:
        set_unsat_cl_id(c.stats.id);
        solver->ok = false;
        return true;
    case 1 :
        c.set_removed();
        solver->watches.smudge(orig_lit1);
        solver->watches.smudge(orig_lit2);
        delayedEnqueue.push_back(make_tuple(c[0], c.stats.id));
        run_stats.removedLongLits += orig_size;
        return true;
    case 2:
        c.set_removed();
        solver->watches.smudge(orig_lit1);
        solver->watches.smudge(orig_lit2);

        solver->attach_bin_clause(c[0], c[1], c.red(), c.stats.id);
        run_stats.removedLongLits += orig_size;
        return true;

    default:
        Lit* at = my_lit_find(c, orig_lit1);
        if (at != nullptr) {
            std::swap(c[0], *at);
        }
        Lit* at2 = my_lit_find(c, orig_lit2);
        if (at2 != nullptr) {
            std::swap(c[1], *at2);
        }
        if (at != nullptr && at2 != nullptr) {
            delayed_attach_or_free.pop_back();
            if (c.red()) {
                solver->lit_stats.red_lits += c.size();
            } else {
                solver->lit_stats.irred_lits += c.size();
            }
        } else {
            c.set_removed();
            solver->watches.smudge(orig_lit1);
            solver->watches.smudge(orig_lit2);
        }

        run_stats.removedLongLits += orig_size - c.size();
        return false;
    }

    release_assert(false);
}

void VarReplacer::set_sub_var_during_solution_extension(uint32_t var, const uint32_t sub_var)
{
    assert(table.size() > sub_var);
    assert(solver->model.size() > var);
    const lbool to_set = solver->model[var] ^ table[sub_var].sign();
    const uint32_t sub_var_inter = solver->map_outer_to_inter(sub_var);
    assert(solver->var_data[sub_var_inter].removed == Removed::replaced);
    assert(solver->model_value(sub_var) == l_Undef);

    verb_print(11, "Varreplace-extend: setting outer " << sub_var+1
        << " to " << to_set << " because of " << var+1);
    solver->model[sub_var] = to_set;
}

//NOTE: 'var' is OUTER
void VarReplacer::extend_model(const uint32_t var)
{
    assert(solver->model[var] != l_Undef);
    auto it = reverse_table.find(var);
    if (it == reverse_table.end()) return;

    assert(it->first == var);
    for(const uint32_t sub_var: it->second)
        set_sub_var_during_solution_extension(var, sub_var);
}

void VarReplacer::extend_pop_queue(vector<Lit>& pop)
{
    vector<Lit> extra;
    for (Lit p: pop) {
        const auto& repl = reverse_table[p.var()];
        for(uint32_t x: repl) {
            extra.push_back(Lit(x, table[x].sign() ^ p.sign()));
        }
    }

    for(Lit x: extra) {
        pop.push_back(x);
    }
}

void VarReplacer::extend_model_already_set()
{
    assert(solver->model.size() == solver->nVarsOuter());
    for (auto& it : reverse_table) {
        if (solver->model_value(it.first) == l_Undef) continue;
        for(const uint32_t sub_var: it.second)
            set_sub_var_during_solution_extension(it.first, sub_var);
    }
}

void VarReplacer::extend_model_all() {
    assert(solver->model.size() == solver->nVarsOuter());
    for (const auto& m: reverse_table) {
        if (solver->model_value(m.first) == l_Undef) {
            solver->model[m.first] = l_False;
            verb_print(10, "Forced " << m.first << " to some value (false, but could be anything)");
            for(const uint32_t sub_var: m.second)
                set_sub_var_during_solution_extension(m.first, sub_var);
        }
    }
}

void VarReplacer::replaceChecks(const uint32_t var1, const uint32_t var2) const
{

    assert(solver->okay());
    assert(solver->decision_level() == 0);
    assert(solver->value(var1) == l_Undef);
    assert(solver->value(var2) == l_Undef);

    assert(solver->var_data[var1].removed == Removed::none);
    assert(solver->var_data[var2].removed == Removed::none);
}

bool VarReplacer::handleAlreadyReplaced(const Lit lit1, const Lit lit2)
{
    //OOps, already inside, but with inverse polarity, UNSAT
    if (lit1.sign() != lit2.sign()) {
        //lit2 == ~lit1, so these two 'bins' are one-literal clauses
        const int32_t b1 = ++solver->clause_id;
        const int32_t b2 = ++solver->clause_id;
        if (solver->frat->enabled()) {
            solver->emit_bin_by_prop(b1, ~lit1, lit2);
            solver->emit_bin_by_prop(b2, lit1, ~lit2);
        }
        const int32_t u1 = ++solver->clause_id;
        *solver->frat << add << u1 << lit1;
        if (solver->frat->enabled()) *solver->frat << fratchain << b2;
        *solver->frat << fin;
        const int32_t u2 = ++solver->clause_id;
        *solver->frat << add << u2 << ~lit1;
        if (solver->frat->enabled()) *solver->frat << fratchain << b1;
        *solver->frat << fin;
        *solver->frat << add << ++solver->clause_id;
        if (solver->frat->enabled()) *solver->frat << fratchain << u1 << u2;
        *solver->frat << fin;
        (*solver->frat)
        << del << redcl << u2 << ~lit1 << fin
        << del << redcl << u1 << lit1 << fin
        << del << redcl << b2 << lit1 << ~lit2 << fin
        << del << redcl << b1 << ~lit1 << lit2 << fin;
        // the UNSAT one does not need to be deleted, it's automatic
        set_unsat_cl_id(solver->clause_id);
        solver->ok = false;
        return false;
    }

    //Already inside in the correct way, return
    return true;
}

bool VarReplacer::replace_vars_already_set(
    const Lit lit1
    , const lbool val1
    , const Lit lit2
    , const lbool val2
    , const int32_t eqbin_a
    , const int32_t eqbin_b
) {
    if (val1 != val2) {
        //contradictory: units for both lits exist, the equivalence bins from
        //replace() close the loop
        const int32_t u1 = ++solver->clause_id;
        *solver->frat << add << u1 << ~lit1;
        if (solver->frat->enabled()) {
            *solver->frat << fratchain;
            if (val1 == l_True) {
                //~lit1 via (~lit1 | lit2) and unit(~lit2)
                *solver->frat << eqbin_a << solver->unit_cl_IDs[lit2.var()];
            } else {
                *solver->frat << solver->unit_cl_IDs[lit1.var()];
            }
            *solver->frat << fin;
        } else *solver->frat << fin;
        const int32_t u2 = ++solver->clause_id;
        *solver->frat << add << u2 << lit1;
        if (solver->frat->enabled()) {
            *solver->frat << fratchain;
            if (val1 == l_True) {
                *solver->frat << solver->unit_cl_IDs[lit1.var()];
            } else {
                //lit1 via (lit1 | ~lit2) and unit(lit2)
                *solver->frat << eqbin_b << solver->unit_cl_IDs[lit2.var()];
            }
            *solver->frat << fin;
        } else *solver->frat << fin;
        *solver->frat << add << ++solver->clause_id;
        if (solver->frat->enabled()) *solver->frat << fratchain << u1 << u2;
        *solver->frat << fin;
        (*solver->frat)
        << del << redcl << u2 << lit1 << fin
        << del << redcl << u1 << ~lit1 << fin;
        set_unsat_cl_id(solver->clause_id);
        solver->ok = false;
    }

    //Already set, return with correct code
    return solver->okay();
}

bool VarReplacer::handleOneSet(
    const Lit lit1
    , const lbool val1
    , const Lit lit2
    , const lbool val2
    , const int32_t eqbin_a
    , const int32_t eqbin_b
) {
    if (solver->ok) {
        Lit toEnqueue;
        int32_t hint_bin;
        int32_t hint_unit;
        if (val1 != l_Undef) {
            toEnqueue = lit2 ^ (val1 == l_False);
            //lit1 true: lit2 via (~lit1 | lit2); lit1 false: ~lit2 via (lit1 | ~lit2)
            hint_bin = (val1 == l_True) ? eqbin_a : eqbin_b;
            hint_unit = solver->unit_cl_IDs[lit1.var()];
        } else {
            toEnqueue = lit1 ^ (val2 == l_False);
            //lit2 true: lit1 via (lit1 | ~lit2); lit2 false: ~lit1 via (~lit1 | lit2)
            hint_bin = (val2 == l_True) ? eqbin_b : eqbin_a;
            hint_unit = solver->unit_cl_IDs[lit2.var()];
        }
        if (solver->frat->enabled()) {
            const auto id = ++solver->clause_id;
            *solver->frat << add << id << toEnqueue
                << fratchain << hint_bin << hint_unit << fin;
            solver->enqueue_registered_unit<false>(toEnqueue, id);
        } else {
            solver->enqueue<false>(toEnqueue);
        }
        solver->ok = (solver->propagate<false>().isnullptr());
    }
    return solver->okay();
}

bool VarReplacer::replace( uint32_t var1 , uint32_t var2 , const bool xor_is_true) {

    replaceChecks(var1, var2);

    //Move forward
    const Lit lit1 = get_lit_replaced_with(Lit(var1, false));
    const Lit lit2 = get_lit_replaced_with(Lit(var2, false)) ^ xor_is_true;

    //Already inside?
    if (lit1.var() == lit2.var()) {
        return handleAlreadyReplaced(lit1, lit2);
    }

    int32_t ID = ++solver->clause_id;
    int32_t id2 = ++solver->clause_id;
    if (solver->frat->enabled()) {
        solver->emit_bin_by_prop(ID, ~lit1, lit2);
        solver->emit_bin_by_prop(id2, lit1, ~lit2);
    }
    bins_for_frat.push_back(std::tuple<int32_t, Lit, Lit>{ID, ~lit1, lit2});
    bins_for_frat.push_back(std::tuple<int32_t, Lit, Lit>{id2, lit1, ~lit2});

    //None should be removed, only maybe queued for replacement
    assert(solver->var_data[lit1.var()].removed == Removed::none);
    assert(solver->var_data[lit2.var()].removed == Removed::none);

    const lbool val1 = solver->value(lit1);
    const lbool val2 = solver->value(lit2);

    //Both are set
    if (val1 != l_Undef && val2 != l_Undef) {
        return replace_vars_already_set(lit1, val1, lit2, val2, ID, id2);
    }

    //exactly one set
    if ((val1 != l_Undef && val2 == l_Undef)
        || (val2 != l_Undef && val1 == l_Undef)
    ) {
        return handleOneSet(lit1, val1, lit2, val2, ID, id2);
    }

    assert(val1 == l_Undef && val2 == l_Undef);

    const Lit lit1_outer = solver->map_inter_to_outer(lit1);
    const Lit lit2_outer = solver->map_inter_to_outer(lit2);
    return update_table_and_reversetable(lit1_outer, lit2_outer);
}

bool VarReplacer::update_table_and_reversetable(const Lit lit1, const Lit lit2)
{
    if (reverse_table.find(lit1.var()) == reverse_table.end()) {
        reverse_table[lit2.var()].push_back(lit1.var());
        table[lit1.var()] = lit2 ^ lit1.sign();
        replacedVars++;
        return true;
    }

    if (reverse_table.find(lit2.var()) == reverse_table.end()) {
        reverse_table[lit1.var()].push_back(lit2.var());
        table[lit2.var()] = lit1 ^ lit2.sign();
        replacedVars++;
        return true;
    }

    //both have children
    setAllThatPointsHereTo(lit1.var(), lit2 ^ lit1.sign());
    replacedVars++;
    return true;
}

/**
@brief Changes internal graph to set everything that pointed to var to point to lit
*/
void VarReplacer::setAllThatPointsHereTo(const uint32_t var, const Lit lit)
{
    auto it = reverse_table.find(var);
    if (it != reverse_table.end()) {
        for(const uint32_t var2: it->second) {
            assert(table[var2].var() == var);
            if (lit.var() != var2) {
                table[var2] = lit ^ table[var2].sign();
                reverse_table[lit.var()].push_back(var2);
            }
        }
        reverse_table.erase(it);
    }
    table[var] = lit;
    reverse_table[lit.var()].push_back(var);
}

void VarReplacer::checkUnsetSanity()
{
    for(size_t i = 0; i < solver->nVarsOuter(); i++) {
        const Lit repLit = get_lit_replaced_with(Lit(i, false));
        const uint32_t repVar = get_var_replaced_with(i);

        if (solver->var_data[i].removed == Removed::none
            && solver->var_data[repVar].removed == Removed::none
            && solver->value(i) != solver->value(repLit)
        ) {
            cout
            << "Variable " << (i+1)
            << " has been set to " << solver->value(i)
            << " but it has been replaced with lit "
            << get_lit_replaced_with(Lit(i, false))
            << " and that has been set to "
            << solver->value(get_lit_replaced_with(Lit(i, false)))
            << endl;

            assert(solver->value(i) == solver->value(repLit));
            std::exit(-1);
        }
    }

    #ifdef SLOW_DEBUG
    check_no_replaced_var_set();
    #endif
}

bool VarReplacer::add_xor_as_bins(const BinaryXor& bin_xor)
{
    //the SCC-found equivalence bins are UP-implied by the implication cycle
    vector<int32_t> hints;
    const bool fr = solver->frat->enabled();

    ps_tmp[0] = Lit(bin_xor.vars[0], false);
    ps_tmp[1] = Lit(bin_xor.vars[1], true ^ bin_xor.rhs);
    if (fr) solver->prop_hints_for_bin(ps_tmp[0], ps_tmp[1], hints);
    solver->add_clause_int(ps_tmp, false, nullptr, true, nullptr, true,
                           lit_Undef, false, false, fr ? &hints : nullptr);
    if (!solver->ok) return false;

    ps_tmp[0] = Lit(bin_xor.vars[0], true);
    ps_tmp[1] = Lit(bin_xor.vars[1], false ^ bin_xor.rhs);
    if (fr) solver->prop_hints_for_bin(ps_tmp[0], ps_tmp[1], hints);
    solver->add_clause_int(ps_tmp, false, nullptr, true, nullptr, true,
                           lit_Undef, false, false, fr ? &hints : nullptr);
    if (!solver->ok) return false;

    return true;
}

bool VarReplacer::has_equivalences(uint64_t* bogoprops_given) {
    scc_finder->performSCC(bogoprops_given);
    const bool found = scc_finder->get_num_binxors_found() > 0;
    scc_finder->clear_binxors();
    return found;
}

bool VarReplacer::replace_if_enough_is_found(const size_t limit, uint64_t* bogoprops_given, bool *replaced) {
    if (replaced) *replaced = false;

    scc_finder->performSCC(bogoprops_given);
    if (scc_finder->get_num_binxors_found() < limit) {
        scc_finder->clear_binxors();
        return solver->okay();
    }
    assert(solver->gmatrices.empty());
    assert(solver->gqueuedata.empty());
    solver->unfill_assumptions_set();
    if (replaced) *replaced = true;

    const set<BinaryXor>& xors_found = scc_finder->get_binxors();
    for(BinaryXor bin_xor: xors_found) {
        if (!add_xor_as_bins(bin_xor)) goto end;

        if (solver->value(bin_xor.vars[0]) == l_Undef
            && solver->value(bin_xor.vars[1]) == l_Undef
        ) {
            replace(bin_xor.vars[0], bin_xor.vars[1], bin_xor.rhs);
            if (!solver->okay()) goto end;
        }
    }

    perform_replace();
end:
    if (bogoprops_given) *bogoprops_given += run_stats.bogoprops;
    scc_finder->clear_binxors();
    solver->fill_assumptions_set();
    SLOW_DEBUG_DO(solver->check_assumptions_sanity());

    return solver->okay();
}

size_t VarReplacer::mem_used() const
{
    size_t b = 0;
    b += scc_finder->mem_used();
    b += delayedEnqueue.capacity()*2*sizeof(Lit);
    b += table.capacity()*sizeof(Lit);
    for(const auto& it : reverse_table) {
        b += it.second.capacity()*sizeof(Lit);
    }
    //TODO under-counting
    b += reverse_table.size()*(sizeof(uint32_t) + sizeof(vector<uint32_t>));
    return b;
}

uint32_t VarReplacer::print_equivalent_literals(bool outer_numbering, std::ostream *os) const
{
    uint32_t num = 0;
    vector<Lit> tmp_cl;
    for (uint32_t var = 0; var < table.size(); var++) {
        const Lit lit = table[var];
        if (lit.var() == var)
            continue;

        //They have been renumbered in a way that cannot be dumped
        Lit lit1;
        Lit lit2;
        if (outer_numbering) {
            lit1 = lit;
            lit2 = Lit(var, false);
        } else {
            lit1 = solver->map_outer_to_inter(lit);
            lit2 = solver->map_outer_to_inter(Lit(var, false));

            if (lit1.var() >= solver->nVars() ||
                lit2.var() >= solver->nVars()
            ) {
                continue;
            }
        }

        if (os) {
            tmp_cl.clear();
            tmp_cl.push_back(~lit1);
            tmp_cl.push_back(lit2);
            std::sort(tmp_cl.begin(), tmp_cl.end());

            *os
            << tmp_cl[0] << " "
            << tmp_cl[1]
            << " 0\n";

            tmp_cl[0] ^= true;
            tmp_cl[1] ^= true;

            *os
            << tmp_cl[0] << " "
            << tmp_cl[1]
            << " 0\n";
        }
        num++;
    }
    return num;
}

void VarReplacer::print_some_stats(const double global_cpu_time, const string& prefix) const
{
    print_stats_line(prefix, "vrep replace time"
        , global_stats.cpu_time
        , stats_line_percent(global_stats.cpu_time, global_cpu_time)
        , "% time"
    );

    print_stats_line(prefix, "vrep tree roots"
        , getNumTrees()
    );

    print_stats_line(prefix, "vrep trees' crown"
        , get_num_replaced_vars()
        , float_div(get_num_replaced_vars(), getNumTrees())
        , "leafs/tree"
    );
}

void VarReplacer::Stats::print(const size_t nVars, const string& prefix) const
{
        cout << prefix << "--------- VAR REPLACE STATS ----------" << endl;
        print_stats_line(prefix, "time"
            , cpu_time
            , float_div(cpu_time, num_calls)
            , "per call"
        );

        print_stats_line(prefix, "trees' crown"
            , actuallyReplacedVars
            , stats_line_percent(actuallyReplacedVars, nVars)
            , "% of vars"
        );

        print_stats_line(prefix, "0-depth assigns"
            , zero_depth_assigns
            , stats_line_percent(zero_depth_assigns, nVars)
            , "% vars"
        );

        print_stats_line(prefix, "lits replaced"
            , replaced_lits
        );

        print_stats_line(prefix, "bin cls removed"
            , removedBinClauses
        );

        print_stats_line(prefix, "long cls removed"
            , removedLongClauses
        );

        print_stats_line(prefix, "long lits removed"
            , removedLongLits
        );

         print_stats_line(prefix, "bogoprops"
            , bogoprops
        );
        cout << prefix << "--------- VAR REPLACE STATS END ----------" << endl;
}

void VarReplacer::Stats::print_short(const Solver* solver) const
{
    verb_print(1, "[vrep]"
    << " vars " << actuallyReplacedVars
    << " lits " << replaced_lits
    << " rem-bin-cls " << removedBinClauses
    << " rem-long-cls " << removedLongClauses
    << " BP " << bogoprops/(1000*1000) << "M"
    << solver->conf.print_times(cpu_time));
}

VarReplacer::Stats& VarReplacer::Stats::operator+=(const Stats& other)
{
    num_calls += other.num_calls;
    cpu_time += other.cpu_time;
    replaced_lits += other.replaced_lits;
    zero_depth_assigns += other.zero_depth_assigns;
    actuallyReplacedVars += other.actuallyReplacedVars;
    removedBinClauses += other.removedBinClauses;
    removedLongClauses += other.removedLongClauses;
    removedLongLits += other.removedLongLits;
    bogoprops += other.bogoprops;

    return *this;
}

void VarReplacer::build_fast_inter_replace_lookup()
{
    fast_inter_replace_lookup.clear();
    fast_inter_replace_lookup.reserve(solver->nVars());
    for(uint32_t var = 0; var < solver->nVars(); var++) {
        fast_inter_replace_lookup.push_back(get_lit_replaced_with(Lit(var, false)));
    }
}

void VarReplacer::destroy_fast_inter_replace_lookup()
{
    vector<Lit> tmp;
    fast_inter_replace_lookup.swap(tmp);
}

Lit VarReplacer::get_lit_replaced_with(Lit lit) const
{
    lit = solver->map_inter_to_outer(lit);
    Lit lit2 = get_lit_replaced_with_outer(lit);
    return solver->map_outer_to_inter(lit2);
}

// Takes inter, outputs inter
uint32_t VarReplacer::get_var_replaced_with(uint32_t var) const
{
    var = solver->map_inter_to_outer(var);
    uint32_t var2 = table[var].var();
    return solver->map_outer_to_inter(var2);
}

vector<uint32_t> VarReplacer::get_vars_replacing(uint32_t var) const
{
    vector<uint32_t> ret;
    var = solver->map_inter_to_outer(var);
    auto it = reverse_table.find(var);
    if (it != reverse_table.end()) {
        for(uint32_t v: it->second) {
            ret.push_back(solver->map_outer_to_inter(v));
        }
    }

    return ret;
}

vector<pair<Lit, Lit>> VarReplacer::get_all_binary_xors_outer() const
{
    vector<pair<Lit, Lit>> ret;
    for (size_t i = 0; i < table.size(); i++) {
        if (table[i] != Lit(i, false)) {
            ret.emplace_back(Lit(i, false), table[i]);
        }
    }
    return ret;
}

bool VarReplacer::get_scc_depth_warning_triggered() const
{
    return scc_finder->depth_warning_triggered();
}
