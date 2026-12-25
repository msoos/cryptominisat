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

#include <iomanip>
#include <algorithm>
#include <random>

#include "constants.h"
#include "distillerbin.h"
#include "clausecleaner.h"
#include "time_mem.h"
#include "solver.h"
#include "watchalgos.h"
#include "clauseallocator.h"
#include "sqlstats.h"


using namespace CMSat;
using std::cout;
using std::endl;



DistillerBin::DistillerBin(Solver* _solver) :
    solver(_solver)
{}

bool DistillerBin::distill()
{
    assert(solver->ok);
    num_calls++;
    run_stats.clear();
    frat_func_start();

    // distill_bin_cls_all returns solver->okay(); ignore the return value
    // since the post-amble below works whether or not we hit UNSAT.
    (void)distill_bin_cls_all(1.0);

    //Mostly useless: run less often
    const uint64_t useful = run_stats.cl_removed + run_stats.num_cl_shorten;
    if (useful*50 < run_stats.checked_clauses) backoff = std::min(backoff*2.0, 16.0);
    else backoff = std::max(backoff/2.0, 1.0);

    global_stats += run_stats;
    if (solver->conf.verbosity) run_stats.print_short(solver);
    run_stats.clear();
    frat_func_end();

    return solver->okay();
}

// returns solver->okay()
bool DistillerBin::distill_bin_cls_all( double time_mult) {
    assert(solver->ok);
    if (time_mult == 0.0) return solver->okay();
    verb_print(6, "Doing distillation branch for long clauses");

    double my_time = cpu_time();
    const size_t orig_trail_size = solver->trail_size();
    frat_func_start();

    //Time-limiting
    max_num_props =
        solver->conf.distill_long_cls_time_limitM*200LL*1000ULL
        *solver->conf.global_timeout_multiplier;

    if (solver->lit_stats.irred_lits + solver->lit_stats.red_lits <
            (500ULL*1000ULL*solver->conf.var_and_mem_out_mult)
    ) {
        max_num_props *=2;
    }
    max_num_props *= time_mult;
    const int64_t rel = solver->conf.distill_bin_effort*(double)(solver->all_bogoprops() - last_all_props);
    if (!solver->conf.abs_inproc_budgets)
        max_num_props = std::min<int64_t>(max_num_props, std::max<int64_t>(rel, 1000LL*1000LL));
    orig_maxNumProps = max_num_props;

    //stats setup
    old_bogo_props = solver->prop_stats.bogo_props;
    uint32_t potential_size = solver->bin_tri.irred_bins;
    run_stats.potential_clauses += potential_size;
    run_stats.num_called += 1;

    bool time_out = false;
    vector<Lit> todo;
    todo.reserve(solver->nVars() * 2);
    for(uint32_t i = 0; i < solver->nVars()*2; i ++) {
        todo.push_back(Lit::toLit(i));
    }
    std::shuffle(todo.begin(), todo.end(), solver->mtrand);
    done.clear();
    done.resize(solver->nVars()*2, 0);
    for(const Lit lit: todo) {
        time_out = go_through_bins(lit);
        if (time_out || !solver->okay()) break;
    }

    const double time_used = cpu_time() - my_time;
    const double time_remain = float_div(
        max_num_props - ((int64_t)solver->prop_stats.bogo_props-(int64_t)old_bogo_props),
        orig_maxNumProps);
        verb_print(2, "[distill-bin] cls" << " tried: "
                << run_stats.checked_clauses << "/" << potential_size);
    if (solver->sql_stats) {
        solver->sql_stats->time_passed(
            solver
            , "distill bin cls"
            , time_used
            , time_out
            , time_remain
        );
    }
    frat_func_end();

    //Update stats
    run_stats.time_used += time_used;
    run_stats.zero_depth_assigns += solver->trail_size() - orig_trail_size;
    last_all_props = solver->all_bogoprops();

    return solver->okay();
}

bool DistillerBin::out_of_budget()
{
    if ((int64_t)solver->prop_stats.bogo_props-(int64_t)old_bogo_props >= max_num_props
        || solver->must_interrupt_asap()
    ) {
        verb_print(3, "Need to finish distillation -- ran out of prop (=allocated time)");
        run_stats.time_out++;
        return true;
    }
    return false;
}

void DistillerBin::set_cands_marked(const Lit lit1, const bool mark)
{
    for(const auto& c: cands) {
        auto& w1 = find_watched_of_bin(solver->watches, lit1, c.lit2, false, c.ID);
        auto& w2 = find_watched_of_bin(solver->watches, c.lit2, lit1, false, c.ID);
        if (mark) { w1.mark_bin_cl(); w2.mark_bin_cl(); }
        else { w1.unmark_bin_cl(); w2.unmark_bin_cl(); }
    }
}

void DistillerBin::remove_bin(const Lit lit1, const Lit lit2, const int32_t ID, const vector<int32_t>& implied_by)
{
    solver->detach_bin_clause(lit1, lit2, false, ID);
    (*solver->frat) << del << ID << lit1 << lit2 << fratchain << implied_by << fin;
}

vector<int32_t> DistillerBin::trail_reasons(const PropBy confl)
{
    vector<int32_t> ids;
    if (!solver->frat->enabled()) return ids;
    vector<int32_t> rsns;
    solver->collect_trail_seg_hints(solver->trail_begin_of_level(0), ids, rsns);
    if (!confl.isnullptr()) rsns.push_back(solver->get_confl_id(confl, ids));
    ids.insert(ids.end(), rsns.begin(), rsns.end());
    return ids;
}

// Tests all irred bins (lit1, x) with a single propagation of ~lit1, with all
// of them disabled at once. Each one found implied is implied by the formula
// without any of them, so they can all be removed together. Returns timeout.
bool DistillerBin::go_through_bins(const Lit lit1)
{
    done[lit1.toInt()] = 1;
    cands.clear();
    solver->watches[lit1].copyTo(tmp);
    for (const auto& w: tmp) {
        if (!w.is_bin() || w.red() || done[w.lit2().toInt()]) continue;
        if (out_of_budget()) return true;

        const Lit lit2 = w.lit2();
        run_stats.checked_clauses++;
        max_num_props -= solver->watches[lit1].size();
        max_num_props -= solver->watches[lit2].size();
        max_num_props -= 2;
        if (solver->value(lit1) == l_True || solver->value(lit2) == l_True) {
            remove_bin(lit1, lit2, w.get_id());
            run_stats.cl_removed++;
            continue;
        }
        cands.push_back({lit2, w.get_id()});
    }
    if (cands.empty()) return false;

    assert(solver->prop_at_head());
    assert(solver->decision_level() == 0);
    set_cands_marked(lit1, true);
    to_rem.clear();
    to_rem_reasons.clear();
    fallback.clear();
    bool timeout = false;

    solver->new_decision_level();
    solver->enqueue<true>(~lit1);
    if (!solver->propagate<true, false, true>().isnullptr()) {
        fallback = cands;
    } else {
        for(const auto& c: cands) {
            const lbool val = solver->value(c.lit2);
            if (val == l_True) {
                to_rem.push_back(c);
                if (solver->frat->enabled()) to_rem_reasons.push_back(trail_reasons(PropBy()));
            } else if (val == l_False) fallback.push_back(c);
            else {
                if (out_of_budget()) { timeout = true; break; }
                solver->new_decision_level();
                solver->enqueue<true>(~c.lit2);
                const PropBy confl = solver->propagate<true, false, true>();
                if (!confl.isnullptr()) {
                    to_rem.push_back(c);
                    if (solver->frat->enabled()) to_rem_reasons.push_back(trail_reasons(confl));
                }
                solver->cancel_until<false, true>(1);
            }
        }
    }
    solver->cancel_until<false, true>(0);
    set_cands_marked(lit1, false);

    for(size_t i = 0; i < to_rem.size(); i++) {
        if (to_rem_reasons.empty()) remove_bin(lit1, to_rem[i].lit2, to_rem[i].ID);
        else remove_bin(lit1, to_rem[i].lit2, to_rem[i].ID, to_rem_reasons[i]);
    }
    run_stats.cl_removed += to_rem.size();

    // Implies a unit, needs the per-bin path for the proof
    for(const auto& c: fallback) {
        if (timeout || (timeout = out_of_budget())) break;
        if (solver->value(lit1) == l_True || solver->value(c.lit2) == l_True) {
            remove_bin(lit1, c.lit2, c.ID);
            run_stats.cl_removed++;
            continue;
        }
        if (!try_distill_bin(lit1, c.lit2, c.ID)) return false;
    }
    return timeout;
}

bool DistillerBin::try_distill_bin(
    Lit lit1,
    Lit lit2,
    const int32_t ID
) {
    assert(solver->okay());
    assert(solver->prop_at_head());
    assert(solver->decision_level() == 0);

    //Try different ordering
    if (rnd_uint(solver->mtrand, 1) == 1) std::swap(lit1, lit2);

    //Disable this clause
    find_watched_of_bin(solver->watches, lit1, lit2, false, ID).mark_bin_cl();
    find_watched_of_bin(solver->watches, lit2, lit1, false, ID).mark_bin_cl();

    vector<int32_t> reasons;
    bool have_reasons = false;
    solver->new_decision_level();
    PropBy confl;
    solver->enqueue<true>(~lit1);
    confl = solver->propagate<true, false, true>();

    if (confl.isnullptr()) {
        if (solver->value(lit2) == l_True) {
            //clause can be removed
            reasons = trail_reasons(PropBy());
            have_reasons = true;
            confl = PropBy(ClOffset(0));
        } else if (solver->value(lit2) == l_False) {
            //Unit derived. Hints: the propagations from ~lit1, then the bin
            vector<int32_t> hints;
            if (solver->frat->enabled()) {
                vector<int32_t> rsns;
                solver->collect_trail_seg_hints(
                    solver->trail_begin_of_level(0), hints, rsns);
                //lit2 may be false at level 0 already
                if (solver->var_data[lit2.var()].level == 0) {
                    assert(solver->unit_cl_IDs[lit2.var()] != 0);
                    hints.push_back(solver->unit_cl_IDs[lit2.var()]);
                }
                hints.insert(hints.end(), rsns.begin(), rsns.end());
                hints.push_back(ID);
            }
            solver->cancel_until<false, true>(0);
            vector<Lit> x = {lit1};
            solver->add_clause_int(x, false, nullptr, true, nullptr, true,
                lit_Undef, false, false,
                solver->frat->enabled() ? &hints : nullptr);
            solver->detach_bin_clause(lit1, lit2, false, ID);
            (*solver->frat) << del << ID << lit1 << lit2 << fin;
            run_stats.num_cl_shorten++;
            return solver->okay();
        } else if (solver->value(lit2) == l_Undef) {
            solver->enqueue<true>(~lit2);
            confl = solver->propagate<true, false, true>();
        }
    }

    if (!confl.isnullptr()) {
        if (!have_reasons) reasons = trail_reasons(confl);
        solver->cancel_until<false, true>(0);
        remove_bin(lit1, lit2, ID, reasons);
        run_stats.cl_removed++;
        return true;
    }

    //Nothing happened
    solver->cancel_until<false, true>(0);
    auto &w1 = find_watched_of_bin(solver->watches, lit1, lit2, false, ID);
    assert(w1.bin_cl_marked());
    w1.unmark_bin_cl();

    auto &w2 = find_watched_of_bin(solver->watches, lit2, lit1, false, ID);
    assert(w2.bin_cl_marked());
    w2.unmark_bin_cl();

    return true;
}

DistillerBin::Stats& DistillerBin::Stats::operator+=(const Stats& other)
{
    time_used += other.time_used;
    time_out += other.time_out;
    zero_depth_assigns += other.zero_depth_assigns;
    num_cl_shorten += other.num_cl_shorten;
    num_lits_rem += other.num_lits_rem;
    checked_clauses += other.checked_clauses;
    potential_clauses += other.potential_clauses;
    num_called += other.num_called;
    cl_removed += other.cl_removed;

    return *this;
}

void DistillerBin::Stats::print_short(const Solver* solver) const
{
    verb_print(1, "[distill-bin]"
    << " useful/checked/potential: " << num_cl_shorten+cl_removed
    << "/" << checked_clauses << "/" << potential_clauses
    << " lits-rem: " << num_lits_rem
    << " cl-rem: " << cl_removed
    << " 0-depth-assigns: " << zero_depth_assigns
    << solver->conf.print_times(time_used, time_out));
}

void DistillerBin::Stats::print(const size_t nVars, const string& pre) const
{
    cout << pre << "-------- DISTILL-BIN STATS --------" << endl;
    print_stats_line(pre, "time"
        , time_used
        , ratio_for_stat(time_used, num_called)
        , "per call"
    );

    print_stats_line(pre, "timed out"
        , time_out
        , stats_line_percent(time_out, num_called)
        , "% of calls"
    );

    print_stats_line(pre, "distill/checked/potential"
        , num_cl_shorten
        , checked_clauses
        , potential_clauses
    );

    print_stats_line(pre, "lits-rem",
        num_lits_rem
    );
    print_stats_line(pre, "0-depth-assigns",
        zero_depth_assigns
        , stats_line_percent(zero_depth_assigns, nVars)
        , "% of vars"
    );
    cout << pre << "-------- DISTILL STATS END --------" << endl;
}

double DistillerBin::mem_used() const
{
    double mem_used = sizeof(DistillerBin);
    mem_used += lits.size()*sizeof(Lit);
    return mem_used;
}
