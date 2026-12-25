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

#include "distillerlongwithimpl.h"
#include "clausecleaner.h"
#include "constants.h"
#include "time_mem.h"
#include "solver.h"
#include "watchalgos.h"
#include "clauseallocator.h"
#include "reducedb.h"
#include "sqlstats.h"

#include <algorithm>
#include <iomanip>
using namespace CMSat;
using std::cout;
using std::endl;



DistillerLongWithImpl::DistillerLongWithImpl(Solver* _solver) :
    solver(_solver)
    , seen(solver->seen)
    , seen2(solver->seen2)
    , num_calls(0)
{}

bool DistillerLongWithImpl::distill_long_with_implicit(const bool also_strengthen)
{
    SLOW_DEBUG_DO(solver->check_seen_clean());
    SLOW_DEBUG_DO(solver->check_seen2_clean());
    assert(solver->ok);
    num_calls++;
    if (!solver->clause_cleaner->remove_and_clean_all()) goto end;
    frat_func_start();

    run_stats.red_watch_based.clear();
    run_stats.irred_watch_based.clear();

    if (!sub_str_all_cl_with_watch(solver->long_irred_cls, false, false))
        goto end;

    if (solver->long_red_cls[0].size() > 0
        && !sub_str_all_cl_with_watch(solver->long_red_cls[0], true, false)
    ) {
        goto end;
    }

    if (also_strengthen) {
        if (!sub_str_all_cl_with_watch(solver->long_irred_cls, false, true))
            goto end;

        if (solver->long_red_cls[0].size() > 0
            && !sub_str_all_cl_with_watch(solver->long_red_cls[0], true, true)
        ) {
            goto end;
        }
    }

end:
    global_stats += run_stats;
    if (solver->conf.verbosity) run_stats.print_short(solver);
    SLOW_DEBUG_DO(solver->check_seen_clean());
    SLOW_DEBUG_DO(solver->check_seen2_clean());
    run_stats.clear();
    frat_func_end();

    return solver->okay();
}

void DistillerLongWithImpl::strengthen_clause_with_watch(
    const Lit lit
    , const Watched* wit
) {
    //Strengthening w/ bin
    if (wit->is_bin()
        && seen[lit.toInt()] //We haven't yet removed it
    ) {
        if (seen[(~wit->lit2()).toInt()]) {
            thisremLitBin++;
            seen[(~wit->lit2()).toInt()] = 0;
            if (solver->frat->enabled()) str_bin_ids.push_back(wit->get_id());
        }
    }
}

bool DistillerLongWithImpl::subsume_clause_with_watch(
    const Lit lit
    , Watched* wit
    , const Clause& cl
) {
    //Subsumption w/ bin
    if (wit->is_bin() &&
        seen2[wit->lit2().toInt()]
    ) {
        //If subsuming irred with redundant, make the redundant into irred
        if (wit->red() && !cl.red()) {
            wit->setRed(false);
            time_available -= (long)solver->watches[wit->lit2()].size()*3;
            find_watched_of_bin(solver->watches, wit->lit2(), lit, true, wit->get_id()).setRed(false);
            solver->bin_tri.red_bins--;
            solver->bin_tri.irred_bins++;
        }
        watch_based_data.subBin++;
        isSubsumed = true;
        if (solver->frat->enabled()) {
            const size_t at = std::find(lits2.begin(), lits2.end(), wit->lit2()) - lits2.begin();
            if (at >= cl.size()) sub_bin_ids.push_back(ext_bin_ids[at - cl.size()]);
            sub_bin_ids.push_back(wit->get_id());
        }
        return true;
    }

    //Extension w/ bin
    if (wit->is_bin()
        && !wit->red()
        && !seen2[(~(wit->lit2())).toInt()]
    ) {
        seen2[(~(wit->lit2())).toInt()] = 1;
        lits2.push_back(~(wit->lit2()));
        if (solver->frat->enabled()) ext_bin_ids.push_back(wit->get_id());
    }

    return false;
}

void DistillerLongWithImpl::str_and_sub_using_watch(
    Clause& cl
    , const Lit lit
    , const bool also_strengthen
) {
    //Go through the watchlist
    watch_subarray thisW = solver->watches[lit];
    time_available -= (long)thisW.size()*2 + 5;
    for(Watched* wit = thisW.begin(), *wend = thisW.end()
        ; wit != wend
        ; wit++
    ) {
        //Can't do anything with a clause
        if (!wit->is_bin()) continue;

        time_available -= 5;

        if (also_strengthen) strengthen_clause_with_watch(lit, wit);

        const bool subsumed = subsume_clause_with_watch(lit, wit, cl);
        if (subsumed) return;
    }
}

void DistillerLongWithImpl::strsub_with_watch( bool also_strengthen , Clause& cl) {
    //Go through each literal and subsume/strengthen with it
    Lit *lit2 = cl.begin();
    lit2++;
    for (const Lit
        *lit = cl.begin(), *end = cl.end()
        ; lit != end && !isSubsumed
        ; lit++, lit2++
    ) {
        if (lit2 < end) solver->watches.prefetch(lit2->toInt());
        str_and_sub_using_watch(cl, *lit, also_strengthen);
    }
    assert(lits2.size() > 1);
}

bool DistillerLongWithImpl::sub_str_cl_with_watch( ClOffset& offset , const bool also_strengthen) {
    Clause& cl = *solver->cl_alloc.ptr(offset);
    assert(cl.size() > 2);
    verb_print(10, "Examining str clause:" << cl);

    time_available -= (long)cl.size()*2;
    tmp_stats.totalLits += cl.size();
    tmp_stats.triedCls++;
    isSubsumed = false;
    thisremLitBin = 0;
    str_bin_ids.clear();
    ext_bin_ids.clear();
    sub_bin_ids.clear();

    //Fill 'seen'
    lits2.clear();
    for (const Lit lit: cl) {
        seen[lit.toInt()] = 1;
        seen2[lit.toInt()] = 1;
        lits2.push_back(lit);
    }

    strsub_with_watch(also_strengthen, cl);

    //Clear 'seen2'
    time_available -= (long)lits2.size()*3;
    for (const Lit lit: lits2) seen2[lit.toInt()] = 0;

    //Clear 'seen' and fill new clause data
    lits.clear();
    time_available -= (long)cl.size()*3;
    for (const Lit lit: cl) {
        if (!isSubsumed && seen[lit.toInt()]) lits.push_back(lit);
        seen[lit.toInt()] = 0;
    }
    if (isSubsumed) return true;

    //Nothing to do
    if (lits.size() == cl.size()) return false;

    return remove_or_shrink_clause(cl, offset);
}

//returns FALSE in case clause is shortened, and TRUE in case it is removed
bool DistillerLongWithImpl::remove_or_shrink_clause(Clause& cl, ClOffset& offset)
{
    //Remove or shrink clause
    time_available -= (long)cl.size()*10;
    watch_based_data.remLitBin += thisremLitBin;
    tmp_stats.shrinked++;
    time_available -= (long)lits.size()*2 + 50;
    ClauseStats backup_stats(cl.stats);
    //strict hints: the strengthening bins in reverse removal order, orig last
    vector<int32_t> hints;
    if (solver->frat->enabled()) {
        hints.assign(str_bin_ids.rbegin(), str_bin_ids.rend());
        hints.push_back(cl.stats.id);
    }
    Clause* c2 = solver->add_clause_int(lits, cl.red(), &backup_stats,
        true, nullptr, true, lit_Undef, false, false,
        solver->frat->enabled() ? &hints : nullptr);
    if (c2 != nullptr) {
        solver->detach_clause(offset);
        // new clause will inherit this clause's ID
        // so let's set this to 0, this way, when we free() it, it won't be
        // deleted as per cl_last_in_solver
        solver->free_cl(offset, false);
        offset = solver->cl_alloc.get_offset(c2);
        return false;
    }

    //Implicit clause or non-existent after addition, remove
    return true;
}

void DistillerLongWithImpl::randomise_order_of_clauses(vector<ClOffset>& clauses) {
    time_available -= (long)clauses.size()*2;
    std::shuffle(clauses.begin(), clauses.end(), solver->mtrand);
}

uint64_t DistillerLongWithImpl::calc_time_available(
    const bool also_strengthen
    , const bool red
) const {
    //If it hasn't been to successful until now, don't do it so much
    const Stats::WatchBased* stats = nullptr;
    if (red) {
        stats = &(global_stats.red_watch_based);
    } else {
        stats = &(global_stats.irred_watch_based);
    }

    uint64_t maxCountTime =
        solver->conf.watch_based_str_time_limitM*1000LL*1000LL
        *solver->conf.global_timeout_multiplier;
    if (!also_strengthen) {
        maxCountTime *= 2;
    }
    if (stats->num_called > 2
        && stats->triedCls > 0 //avoid division by zero
        && stats->totalLits > 0 //avoid division by zero
        && float_div(stats->numClSubsumed, stats->triedCls) < 0.05
        && float_div(stats->num_lits_rem, stats->totalLits) < 0.05
    ) {
        maxCountTime *= 0.5;
    }

    return maxCountTime;
}

bool DistillerLongWithImpl::sub_str_all_cl_with_watch(
    vector<ClOffset>& clauses
    , bool red
    , bool also_strengthen
) {
    assert(solver->ok);

    //Stats
    double my_time = cpu_time();

    const int64_t orig_time_available = calc_time_available(also_strengthen, red);
    time_available = orig_time_available;
    tmp_stats = Stats::WatchBased();
    tmp_stats.totalCls = clauses.size();
    tmp_stats.num_called = 1;
    watch_based_data.clear();
    bool need_to_finish = false;

    //don't randomise if it's too large.
    if (clauses.size() < 100*10000*1000) {
        randomise_order_of_clauses(clauses);
    }

    size_t i = 0;
    size_t j = i;
    ClOffset offset;
    const size_t end = clauses.size();
    for ( ; i < end ; i++) {
        if (time_available <= 0 || !solver->okay()) {
            need_to_finish = true;
            tmp_stats.ranOutOfTime++;
        }

        //Check status
        offset = clauses[i];
        if (need_to_finish) goto copy;
        //don't spend the budget on reds that won't survive the next reduce
        if (red && !solver->reduceDB->likely_to_be_kept(*solver->cl_alloc.ptr(offset)))
            goto copy;
        if (sub_str_cl_with_watch(offset, also_strengthen)) {
            if (isSubsumed) *solver->frat << del << *solver->cl_alloc.ptr(offset) << fratchain << sub_bin_ids << fin;
            solver->detach_clause(offset, !isSubsumed);
            solver->free_cl(offset);
            continue;
        }

        copy:
        clauses[j++] = offset;
    }
    clauses.resize(clauses.size() - (i-j));
    #ifdef DEBUG_IMPLICIT_STATS
    solver->check_implicit_stats();
    #endif

    dump_stats_for_sub_str_all_cl_with_watch(red
        , also_strengthen
        , my_time
        , orig_time_available
    );

    return solver->okay();
}

void DistillerLongWithImpl::dump_stats_for_sub_str_all_cl_with_watch(
    bool red
    , bool also_strengthen
    , double my_time
    , double orig_time_available
) {
    //Set stats
    const double time_used = cpu_time() - my_time;
    const bool time_out = time_available < 0;
    const double time_remain = float_div(time_available, orig_time_available);
    tmp_stats.numClSubsumed += watch_based_data.get_cl_subsumed();
    tmp_stats.num_lits_rem += watch_based_data.get_lits_rem();
    tmp_stats.cpu_time = time_used;
    if (red) {
        run_stats.red_watch_based += tmp_stats;
    } else {
        run_stats.irred_watch_based += tmp_stats;
    }
    if (solver->conf.verbosity >= 10) {
        cout << "red:" << red << " alsostrenghten:" << also_strengthen << endl;
    }
    if (solver->conf.verbosity >= 1) {
        watch_based_data.print(solver->conf.prefix.c_str());
        verb_print(1, "[distill-with-bin-ext]"
                << solver->conf.print_times(time_used, time_out, time_remain));
    }
    if (solver->sql_stats) {
        std::stringstream ss;
        ss << "shorten"
        << (also_strengthen ? " and str" : "")
        << (red ? " red" : " irred")
        <<  " cls"
        ;
        solver->sql_stats->time_passed(
            solver
            , ss.str()
            , time_used
            , time_out
            , time_remain
        );
    }
}

void DistillerLongWithImpl::WatchBasedData::clear()
{
    WatchBasedData tmp;
    *this = tmp;
}

size_t DistillerLongWithImpl::WatchBasedData::get_cl_subsumed() const
{
    return subBin;
}

size_t DistillerLongWithImpl::WatchBasedData::get_lits_rem() const
{
    return remLitBin;
}

void DistillerLongWithImpl::WatchBasedData::print(const char* prefix) const
{
    cout << prefix << "[distill-with-bin-ext] bin-based"
    << " lit-rem: " << remLitBin
    << " cl-sub: " << subBin
    << endl;
}

DistillerLongWithImpl::Stats& DistillerLongWithImpl::Stats::operator+=(const Stats& other)
{
    irred_watch_based += other.irred_watch_based;
    red_watch_based += other.red_watch_based;
    return *this;
}

void DistillerLongWithImpl::Stats::print_short(const Solver* _solver) const
{
    irred_watch_based.print_short("irred", _solver);
    red_watch_based.print_short("red", _solver);
}

void DistillerLongWithImpl::Stats::print(const string& pre) const
{
    cout << pre << "-------- STRENGTHEN STATS --------" << endl;
    cout << pre << "--> watch-based on irred cls" << endl;
    irred_watch_based.print(pre);

    cout << pre << "--> watch-based on red cls" << endl;
    red_watch_based.print(pre);
    cout << pre << "-------- STRENGTHEN STATS END --------" << endl;
}


void DistillerLongWithImpl::Stats::WatchBased::print_short(
    const string& type, const Solver* solver) const
{
    verb_print(1, "[distill] watch-based "
    << std::setw(5) << type
    << "--"
    << " cl tried " << std::setw(8) << triedCls
    << " cl-sh " << std::setw(5) << shrinked
    << " cl-rem " << std::setw(4) << numClSubsumed
    << " lit-rem " << std::setw(6) << num_lits_rem
    << solver->conf.print_times(cpu_time, ranOutOfTime));
}

void DistillerLongWithImpl::Stats::WatchBased::print(const string& pre) const
{
    print_stats_line(pre, "time"
        , cpu_time
        , ratio_for_stat(cpu_time, num_called)
        , "s/call"
    );

    print_stats_line(pre, "shrinked/tried/total"
        , shrinked
        , triedCls
        , totalCls
    );

    print_stats_line(pre, "subsumed/tried/total"
        , numClSubsumed
        , triedCls
        , totalCls
    );

    print_stats_line(pre, "lits-rem"
        , num_lits_rem
        , stats_line_percent(num_lits_rem, totalLits)
        , "% of lits tried"
    );

    print_stats_line(pre, "called "
        , num_called
        , stats_line_percent(ranOutOfTime, num_called)
        , "% ran out of time"
    );

}

double DistillerLongWithImpl::mem_used() const
{
    double mem = sizeof(DistillerLongWithImpl);
    mem+= lits.size()*sizeof(Lit);
    mem +=lits2.size()*sizeof(Lit);

    return mem;
}
