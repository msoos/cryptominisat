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

#ifndef _DISTILLERBIN_
#define _DISTILLERBIN_

#include <vector>
#include "clause.h"
#include "constants.h"
#include "solvertypes.h"
#include "cloffset.h"
#include "watcharray.h"
#include "propby.h"

namespace CMSat {

using std::vector;

class Solver;
class Clause;

class DistillerBin {
    public:
        explicit DistillerBin(Solver* solver);
        bool distill();

        struct Stats
        {
            void clear()
            {
                Stats _tmp;
                *this = _tmp;
            }

            Stats& operator+=(const Stats& other);
            void print_short(const Solver* solver) const;
            void print(const size_t nVars, const string& pre) const;

            double time_used = 0.0;
            uint64_t time_out = 0;
            uint64_t zero_depth_assigns = 0;
            uint64_t num_cl_shorten = 0;
            uint64_t num_lits_rem = 0;
            uint64_t checked_clauses = 0;
            uint64_t potential_clauses = 0;
            uint64_t num_called = 0;
            uint64_t cl_removed = 0;
        };

        const Stats& get_stats() const;
        double mem_used() const;
        double sched_backoff() const { return backoff; }

    private:

        struct Cand {
            Lit lit2;
            int32_t ID;
        };

        bool try_distill_bin(Lit lit1, Lit lit2, const int32_t ID);
        bool distill_bin_cls_all(double time_mult);
        bool go_through_bins(const Lit lit);
        bool out_of_budget();
        void set_cands_marked(const Lit lit1, const bool mark);
        void remove_bin(const Lit lit1, const Lit lit2, const int32_t ID, const vector<int32_t>& implied_by = {});
        vector<int32_t> trail_reasons(PropBy confl); ///< FRAT: IDs of what was propagated
        Solver* solver;
        vec<Watched> tmp;
        vector<Cand> cands;
        vector<Cand> to_rem;
        vector<vector<int32_t>> to_rem_reasons; ///< FRAT only
        vector<Cand> fallback;
        vector<char> done;
        uint64_t last_all_props = 0;
        double backoff = 1.0;

        //For distill
        vector<Lit> lits;
        uint64_t old_bogo_props;
        int64_t max_num_props;
        int64_t orig_maxNumProps;

        //Global status
        Stats run_stats;
        Stats global_stats;
        size_t num_calls = 0;

};

inline const DistillerBin::Stats& DistillerBin::get_stats() const
{
    return global_stats;
}

} //end namespace

#endif //__DISTILLERALL_WITH_ALL_H__
