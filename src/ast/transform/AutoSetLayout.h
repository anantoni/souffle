/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file AutoSetLayout.h
 *
 * --auto-setlayout: choose set-layout relations and their key columns from the
 * rule text (docs/set-layout.md, "Automatic choice").
 *
 ***********************************************************************/

#pragma once

#include "ast/TranslationUnit.h"
#include "ast/transform/Transformer.h"
#include <string>

namespace souffle::ast::transform {

/**
 * Marks recursive relations as set layout. A column is payload when every recursive rule of
 * the relation copies it unchanged from a payload column of one recursive body atom (a
 * fixpoint over the SCC); the other columns are keys. Relations named "reject" in the
 * verdict file (--auto-setlayout-verdicts, written by a previous run with
 * SOUFFLE_SETLAYOUT_VERDICT) are left alone.
 */
class AutoSetLayoutTransformer : public Transformer {
public:
    std::string getName() const override {
        return "AutoSetLayoutTransformer";
    }

private:
    AutoSetLayoutTransformer* cloning() const override {
        return new AutoSetLayoutTransformer();
    }

    bool transform(TranslationUnit& translationUnit) override;
};

}  // namespace souffle::ast::transform
