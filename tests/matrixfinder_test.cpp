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

#include "gtest/gtest.h"

#include <random>

#include <set>
using std::set;

#include "src/solver.h"
#include "src/gaussian.h"
#include "src/matrixfinder.h"
#include "src/solverconf.h"
using namespace CMSat;
#include "test_helper.h"

struct gauss : public ::testing::Test {
    gauss()
    {
        must_inter.store(false, std::memory_order_relaxed);
        SolverConf conf;
        //conf.verbosity = 20;
        s = new Solver(&conf, &must_inter);
        s->new_vars(40);
        s->conf.gaussconf.min_gauss_xor_clauses = 0;
        mf = new MatrixFinder(s);
    }
    ~gauss()
    {
        delete mf;
        delete s;
    }

    Solver* s;
    MatrixFinder* mf = NULL;
    std::vector<uint32_t> vars;
    std::atomic<bool> must_inter;
    vector<Xor> xs;
    bool can_detach;
};

TEST_F(gauss, min_rows)
{
    //s->conf.verbosity = 20;
    s->conf.gaussconf.min_matrix_rows = 2;
    xs.push_back(str_to_xors("1, 2, 3 = 0")[0]);
    xs.push_back(str_to_xors("1, 2, 3, 4 = 0")[0]);
    s->xorclauses_updated = true;
    s->xorclauses = xs;

    mf->find_matrices(can_detach);

    EXPECT_EQ(s->gmatrices.size(), 1);
}

TEST_F(gauss, min_rows_2)
{
    //s->conf.verbosity = 20;
    s->conf.gaussconf.min_matrix_rows = 3;
    xs.push_back(str_to_xors("1, 2, 3 = 0")[0]);
    xs.push_back(str_to_xors("1, 2, 3, 4 = 0")[0]);
    s->xorclauses_updated = true;
    s->xorclauses = xs;

    mf->find_matrices(can_detach);

    EXPECT_EQ(s->gmatrices.size(), 0);
}

TEST_F(gauss, separate_1)
{
    //s->conf.verbosity = 20;
    s->conf.gaussconf.min_matrix_rows = 1;
    xs.push_back(str_to_xors("1, 2, 3 = 0")[0]);
    xs.push_back(str_to_xors("1, 2, 4, 5 = 0")[0]);
    xs.push_back(str_to_xors("6, 7, 8 = 0")[0]);
    xs.push_back(str_to_xors("6, 7, 9, 10 = 0")[0]);
    s->xorclauses_updated = true;
    s->xorclauses = xs;

    mf->find_matrices(can_detach);
    cout << "s->gmatrices.size(): " << s->gmatrices.size() << endl;

    EXPECT_EQ(s->gmatrices.size(), 2);
}

TEST_F(gauss, separate_2)
{
    //s->conf.verbosity = 20;
    s->conf.gaussconf.min_matrix_rows = 1;
    xs.push_back(str_to_xors("1, 2, 3, 4 = 0")[0]);
    xs.push_back(str_to_xors("4, 5, 6 = 0")[0]);
    xs.push_back(str_to_xors("3, 4, 10 = 0")[0]);

    xs.push_back(str_to_xors("15, 16, 17, 18 = 0")[0]);
    xs.push_back(str_to_xors("11, 15, 19 = 0")[0]);
    xs.push_back(str_to_xors("19, 20, 12, 15 = 0")[0]);
    s->xorclauses_updated = true;
    s->xorclauses = xs;

    mf->find_matrices(can_detach);

    EXPECT_EQ(s->gmatrices.size(), 2);
}

TEST_F(gauss, separate_3)
{
    //s->conf.verbosity = 20;
    s->conf.gaussconf.min_matrix_rows = 1;
    xs.push_back(str_to_xors("1, 2, 3, 10 = 0")[0]);
    xs.push_back(str_to_xors("4, 5, 6, 9 = 0")[0]);
    xs.push_back(str_to_xors("3, 4, 10, 9 = 0")[0]);

    xs.push_back(str_to_xors("11, 15, 16, 17 = 0")[0]);
    xs.push_back(str_to_xors("11, 15, 18, 19 = 0")[0]);
    xs.push_back(str_to_xors("19, 18, 20, 12 = 0")[0]);

    xs.push_back(str_to_xors("21, 22, 23, 28, 29 = 0")[0]);
    xs.push_back(str_to_xors("28, 29 = 0")[0]);
    xs.push_back(str_to_xors("25, 21, 22, 27 = 0")[0]);
    s->xorclauses_updated = true;
    s->xorclauses = xs;

    mf->find_matrices(can_detach);

    EXPECT_EQ(s->gmatrices.size(), 3);
}

struct SolverWithAttach : public Solver {
    using Solver::Solver;
    using PropEngine::attach_xor_clause;
};

//A plain XOR that conflicts must not stop the matrix from finishing its update
TEST(gauss_plain_xor, conflict_keeps_matrix_right)
{
    std::mt19937 rnd(1);
    int conflicts = 0;
    for (int round = 0; round < 200; round++) {
        std::atomic<bool> must_inter(false);
        SolverConf conf;
        SolverWithAttach s(&conf, &must_inter);
        s.new_vars(30);
        s.conf.gaussconf.min_gauss_xor_clauses = 0;
        s.conf.gaussconf.min_matrix_rows = 2;
        const auto rnd_xor = [&]() {
            set<uint32_t> vs;
            while (vs.size() < 4) vs.insert(rnd() % 30);
            return Xor(vector<uint32_t>(vs.begin(), vs.end()), rnd() % 2);
        };
        for (int i = 0; i < 12; i++) s.xorclauses.push_back(rnd_xor());
        s.xorclauses_updated = true;
        MatrixFinder mf(&s);
        bool can_detach;
        if (!mf.find_matrices(can_detach) || !s.init_all_matrices()) continue;
        if (!s.propagate<false>().isnullptr() || s.trail_size() != 0) continue;
        for (int i = 0; i < 12; i++) {
            s.xorclauses.push_back(rnd_xor());
            s.attach_xor_clause(s.xorclauses.size()-1);
        }

        for (int k = 0; k < 20; k++) {
            bool ok = true;
            while (ok) {
                vector<uint32_t> unset;
                for (uint32_t v = 0; v < s.nVars(); v++) if (s.value(v) == l_Undef) unset.push_back(v);
                if (unset.empty()) break;
                s.new_decision_level();
                s.enqueue<false>(Lit(unset[rnd() % unset.size()], rnd() % 2));
                ok = s.propagate<false>().isnullptr();
            }
            conflicts += !ok;
            s.cancel_until(0);
            for (auto& g: s.gmatrices) g->check_invariants();
        }
    }
    EXPECT_GT(conflicts, 1000);
}

int main(int argc, char **argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
