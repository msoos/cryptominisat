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

#ifndef HYPERENGINE_H
#define HYPERENGINE_H

#include "cnf.h"
#include "propby.h"
#include "solvertypes.h"
#include <vector>
#include <set>
#include "propengine.h"
#include "mystack.h"


using std::vector;
using std::set;

namespace CMSat {

class HyperEngine : public PropEngine {
public:
    HyperEngine(const SolverConf *_conf, Solver* solver, std::atomic<bool>* _must_interrupt_inter);
    virtual ~HyperEngine() override;
    size_t mem_used() const;

    bool use_depth_trick = true;
    bool perform_transitive_reduction = true;
    bool timedOutPropagateFull = false;
    Lit propagate_bfs(
        const uint64_t earlyAborTOut = numeric_limits<uint64_t>::max()
    );
    set<BinaryClause> need_to_add_bin_clause;       ///<We store here hyper-binary clauses to be added at the end of propagateFull()
    set<BinaryClause> uselessBin;
    struct UselessBinReason { int32_t id; vector<int32_t> implied_by; };
    vector<UselessBinReason> useless_bin_reasons; ///< FRAT: in the order found, as one can need a later one
    vector<BinaryClause> useless_never_added; ///< FRAT: hyper-bins, deleted with the others as their reasons can need them
    void clear_useless_bins();
    void add_useless_bin_reason(int32_t id, Lit from, Lit to, int32_t last_id);

    ///Add hyper-binary clause given this bin clause
    void  add_hyper_bin(Lit p, const Clause* cl = nullptr);

    ///Add hyper-binary clause given this large clause
    void  add_hyper_bin(Lit p, const Clause& cl);

    //FRAT
    struct GhostBin { int32_t id; Lit l1; Lit l2; };
    vector<GhostBin> ghost_hyper_bins; ///< emitted but never-attached hyper-bins
    void flush_ghost_hyper_bins() {
        for(const auto& g: ghost_hyper_bins)
            *frat << del << redcl << g.id << g.l1 << g.l2 << fin;
        ghost_hyper_bins.clear();
    }

    void  enqueue_with_acestor_info(
        const Lit p, const Lit ancestor, const bool red_step, const int32_t ID);

private:
    Lit   analyzeFail(PropBy propBy);
    Lit   remove_which_bin_due_to_trans_red(Lit conflict, Lit this_ancestor, const bool thisStepRed);
    void  remove_bin_clause(Lit lit, const int32_t ID);
    bool  is_ancestor_of(
        const Lit conflict
        , Lit this_ancestor
        , const bool thisStepRed
        , const bool onlyIrred
        , const Lit looking_for_ancestor
    );

    //Find lowest common ancestor, once 'curr_ancestors' has been filled
    Lit deepest_common_ancestor();

    PropResult prop_bin_with_ancestor_info(
        const Lit p
        , const Watched* k
        , PropBy& confl
    );

    PropResult prop_normal_cl_with_ancestor_info(
        Watched* i
        , Watched*& j
        , const Lit p
        , PropBy& confl
    );

    vector<Lit> curr_ancestors;
    vector<Lit> tmp_orig_ancestors;   ///< FRAT: saved before deepest_common_ancestor() destroys them
    vector<int32_t> tmp_anc_chain;
};

}

#endif //HYPERENGINE_H
