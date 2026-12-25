/******************************************
Copyright (C) 2009-2020 Authors of CryptoMiniSat, see AUTHORS file

SPDX-License-Identifier: MIT
***********************************************/

#include "gtest/gtest.h"

#include "src/frat_check.h"

using namespace CMSat;

struct frat_check_test : public ::testing::Test {
    frat_check_test()
    {
        EXPECT_EQ(c.input(1, {1, 2}), "");
        EXPECT_EQ(c.input(2, {1, -2}), "");
        EXPECT_EQ(c.input(3, {-1, 3, 4}), "");
    }
    FratCheck c;
};

TEST_F(frat_check_test, derived)
{
    EXPECT_EQ(c.derived(4, {1}, {1, 2}), "");
    EXPECT_EQ(c.derived(5, {3, 4}, {4, 3}), "");
    EXPECT_NE(c.derived(6, {3}, {4, 3}), "");
}

TEST_F(frat_check_test, useless_hint_is_allowed)
{
    EXPECT_EQ(c.derived(4, {1}, {3, 1, 2}), "");
}

TEST_F(frat_check_test, order_matters)
{
    EXPECT_NE(c.derived(4, {3, 4}, {1, 2, 3}), "");
    EXPECT_EQ(c.derived(4, {3, 4}, {3, 1, 2}), "");
}

TEST_F(frat_check_test, tautology_and_doubled_literal)
{
    EXPECT_EQ(c.derived(4, {5, -5}, {}), "");
    EXPECT_EQ(c.input(5, {-1, -1}), "");
    EXPECT_EQ(c.derived(6, {2}, {1, 5}), "");
}

TEST_F(frat_check_test, ids)
{
    EXPECT_NE(c.input(1, {5}), "");
    EXPECT_NE(c.derived(4, {1}, {1, 2, 9}), "");
    EXPECT_EQ(c.removed(2, {}), "");
    EXPECT_NE(c.removed(2, {}), "");
    EXPECT_NE(c.derived(4, {1}, {1, 2}), "");
}

TEST_F(frat_check_test, removed)
{
    EXPECT_EQ(c.derived(4, {1}, {1, 2}), "");
    EXPECT_NE(c.removed(1, {1}), "");
    EXPECT_NE(c.removed(3, {4}), "");
    EXPECT_EQ(c.removed(2, {4}), "");
}

TEST_F(frat_check_test, weakened)
{
    EXPECT_NE(c.weakened(1, {9}), "");
    EXPECT_EQ(c.weakened(1, {2, 3}), "");
    EXPECT_NE(c.weakened(1, {}), "");
}

TEST_F(frat_check_test, assumed)
{
    EXPECT_NE(c.implied({3}, {3}), "");
    c.assume(1);
    EXPECT_NE(c.implied({3}, {3}), "");
    EXPECT_EQ(c.implied({3, 4}, {3}), "");
    c.assume(-4);
    EXPECT_EQ(c.implied({3}, {3}), "");
    EXPECT_EQ(c.implied({1}, {}), "");
}

TEST_F(frat_check_test, xors)
{
    c.add_xor(7);
    EXPECT_EQ(c.from_xor(8, {3}, {7}), "");
    EXPECT_NE(c.from_xor(9, {4}, {6}), "");
    EXPECT_EQ(c.remove_xor(7), "");
    EXPECT_NE(c.remove_xor(7), "");
}

int main(int argc, char **argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
