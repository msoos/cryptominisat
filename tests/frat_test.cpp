/******************************************
Copyright (C) 2009-2020 Authors of CryptoMiniSat, see AUTHORS file

SPDX-License-Identifier: MIT
***********************************************/

#include "gtest/gtest.h"

#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "src/frat.h"
#include "test_helper.h"

using namespace CMSat;
using std::string;
using std::vector;

namespace {

struct frat_test : public ::testing::Test {
    void SetUp() override
    {
        #ifdef SLOW_DEBUG
        GTEST_SKIP() << "only the format: the steps are made up, and SLOW_DEBUG checks them";
        #endif
    }
    void start(const bool binary, const bool del_reasons)
    {
        f = open_memstream(&buf, &size);
        frat = std::make_unique<XLRUPFile>(inter_to_outer, binary, del_reasons);
        frat->setFile(f);
    }
    string text()
    {
        frat->flush();
        return {buf, size};
    }
    ~frat_test() override
    {
        frat.reset();
        if (f) fclose(f);
        free(buf);
    }

    vector<uint32_t> inter_to_outer = {0, 1, 2, 3, 4};
    char* buf = nullptr;
    size_t size = 0;
    FILE* f = nullptr;
    std::unique_ptr<Frat> frat;
};

}

TEST_F(frat_test, kinds_of_deletions)
{
    start(false, true);
    const auto cl = str_to_cl("1, -2");
    *frat << del << 7 << cl << fratchain << 3 << 4 << fin;
    *frat << del << irredcl << 8 << cl << fin;
    *frat << del << redcl << 9 << cl << fin;
    *frat << del << eqcl << 10 << cl << fin;
    *frat << weakencl << 11 << cl << fin;
    EXPECT_EQ(text(), "7 d 7 0 3 4 0\n8 d 8 0 0\n9 r 9 0 0\n10 e 10 0 0\n11 w 11 0 0\n");
}

TEST_F(frat_test, kind_does_not_stick)
{
    start(false, true);
    const auto cl = str_to_cl("1, -2");
    *frat << del << redcl << 7 << cl << fin;
    *frat << del << 8 << cl << fin;
    EXPECT_EQ(text(), "7 r 7 0 0\n8 d 8 0 0\n");
}

TEST_F(frat_test, delayed_deletion_gets_reasons)
{
    start(false, true);
    *frat << deldelay << 7 << str_to_cl("1, 2, 3") << fin;
    *frat << add << 8 << str_to_cl("1, 2") << fratchain << 7 << 5 << fin;
    frat->delayed_reason(8);
    frat->delayed_reason(0); //no ID
    *frat << findelay;
    EXPECT_EQ(text(), "8 1 2 0 7 5 0\n7 d 7 0 8 0\n");
}

TEST_F(frat_test, forgotten_deletion_leaves_nothing)
{
    start(false, true);
    *frat << deldelay << 7 << str_to_cl("1, 2, 3") << fin;
    frat->delayed_reason(5);
    frat->forget_delay();
    *frat << deldelay << 8 << str_to_cl("1, 2") << fin << findelay;
    EXPECT_EQ(text(), "8 d 8 0 0\n");
}

TEST_F(frat_test, normal_xlrup_has_no_reasons)
{
    start(false, false);
    const auto cl = str_to_cl("1, -2");
    *frat << del << redcl << 7 << cl << fratchain << 3 << fin;
    *frat << weakencl << 8 << cl << fin;
    EXPECT_EQ(text(), "7 d 7 0\n8 d 8 0\n");
    EXPECT_FALSE(frat->del_reasons_enabled());
}

TEST_F(frat_test, binary)
{
    start(true, true);
    *frat << del << redcl << 7 << str_to_cl("1, -2") << fratchain << 100 << fin;
    //IDs are twice the number, 7 bits a byte
    const string want = {'r', 14, 0, (char)(200 | 0x80), 1, 0};
    EXPECT_EQ(text(), want);
}

int main(int argc, char **argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
