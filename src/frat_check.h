/******************************************
Copyright (C) 2009-2020 Authors of CryptoMiniSat, see AUTHORS file

SPDX-License-Identifier: MIT
***********************************************/

#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace CMSat {

//Checks the steps of a proof as they are written, with SLOW_DEBUG: so it stops in the pass that wrote a wrong one.
//Literals are as in DIMACS. All give what is wrong, or an empty string. XORs are only known by their ID.
class FratCheck
{
public:
    using Cl = std::vector<int>;

    std::string input(const int32_t id, const Cl& cl) { return store(id, cl); }
    std::string derived(const int32_t id, const Cl& cl, const std::vector<int32_t>& hints)
    {
        auto err = follows(id, cl, hints);
        return err.empty() ? store(id, cl) : err;
    }
    std::string from_xor(const int32_t id, const Cl& cl, const std::vector<int32_t>& xor_hints)
    {
        for(const auto& h: xor_hints) if (!xors.count(h)) return "no XOR has the ID " + std::to_string(h);
        return store(id, cl);
    }
    //reasons: may be empty, then there is nothing to check
    std::string removed(const int32_t id, const std::vector<int32_t>& reasons)
    {
        const auto it = cls.find(id);
        if (it == cls.end()) return "it is not there";
        const Cl cl = std::move(it->second);
        cls.erase(it);
        return reasons.empty() ? "" : follows(id, cl, reasons);
    }
    std::string weakened(const int32_t id, const std::vector<int32_t>& resolvents)
    {
        for(const auto& h: resolvents) if (!cls.count(h)) return "resolvent " + std::to_string(h) + " is not there";
        return cls.erase(id) ? "" : "it is not there";
    }
    [[nodiscard]] std::string implied(const Cl& cl, const std::vector<int32_t>& hints) { return follows(0, cl, hints); }
    //From now on, clauses only have to follow if this is true
    void assume(const int lit) { assumed.insert(lit); }
    void add_xor(const int32_t id) { xors.insert(id); }
    std::string remove_xor(const int32_t id) { return xors.erase(id) ? "" : "it is not there"; }

    [[nodiscard]] std::string describe(const int32_t id) const
    {
        const auto it = cls.find(id);
        return std::to_string(id) + ":" + (it == cls.end() ? " not there" : to_str(it->second));
    }
    static std::string to_str(const Cl& cl)
    {
        std::string s;
        for(const int l: cl) s += " " + std::to_string(l);
        return s;
    }

private:
    std::string store(const int32_t id, const Cl& cl)
    {
        return cls.emplace(id, cl).second ? "" : "another clause has this ID:" + to_str(cls.at(id));
    }

    //By unit propagation over the hints, in this order. Those that do nothing are allowed
    std::string follows(const int32_t id, const Cl& cl, const std::vector<int32_t>& hints)
    {
        val.clear();
        for(const int l: cl) val.insert(-l);
        const auto is_true = [&](const int l) { return val.count(l) || assumed.count(l); };
        bool found = std::any_of(cl.begin(), cl.end(), is_true);
        for(const auto& h: hints) {
            const auto it = cls.find(h);
            if (it == cls.end()) return "hint " + std::to_string(h) + (h == id ? " is the clause itself" : " is not there");
            if (found) continue;
            int left = 0;
            bool unit = true, sat = false;
            for(const int l: it->second) {
                if (is_true(l)) { sat = true; break; }
                if (is_true(-l) || l == left) continue;
                if (left != 0) unit = false;
                left = l;
            }
            if (sat || !unit) continue;
            if (left == 0) found = true;
            else val.insert(left);
        }
        return found ? "" : "it does not follow from its hints";
    }

    std::unordered_map<int32_t, Cl> cls;
    std::unordered_set<int32_t> xors;
    std::unordered_set<int> val;
    std::unordered_set<int> assumed;
};

}
