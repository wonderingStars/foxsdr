// simple_view_rows.hpp - A LIST OF THE SIMPLE VIEW THAT IS UPDATED IN PLACE (0.99.122, lane SV2).
//
// Slint's `for` destroys and makes again every item when its model is replaced, and a press whose button went down on the old item is lost with it. 0.99.121 gave the
// station keys a new model every time the signal bars moved, so about half of real clicks did nothing. A list here keeps ONE model for its whole life and writes a
// row only when that row differs.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef FOXSDR_SLINT_SIMPLE_VIEW_ROWS_HPP
#define FOXSDR_SLINT_SIMPLE_VIEW_ROWS_HPP

#include <cstddef>
#include <memory>
#include <vector>

#include <slint.h>

namespace foxsdr::simpleview {

template <class Row>
class SteadyRows {
public:
    // The list becomes `rows`; true when anything had to change. The model is the same object before and after.
    bool set(const std::vector<Row>& rows) {
        bool changed = false;
        for (std::size_t i = 0; i < rows.size(); ++i) {
            if (i >= model_->row_count()) {
                model_->push_back(rows[i]);
                changed = true;
            } else if (const auto old = model_->row_data(i); !old || !(*old == rows[i])) {
                model_->set_row_data(i, rows[i]);
                changed = true;
            }
        }
        while (model_->row_count() > rows.size()) {
            model_->erase(model_->row_count() - 1);
            changed = true;
        }
        return changed;
    }
    std::shared_ptr<slint::Model<Row>> model() const { return model_; }

private:
    std::shared_ptr<slint::VectorModel<Row>> model_ = std::make_shared<slint::VectorModel<Row>>();
};

}  // namespace foxsdr::simpleview

#endif  // FOXSDR_SLINT_SIMPLE_VIEW_ROWS_HPP
