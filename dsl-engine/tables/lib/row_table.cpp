// Copyright 2026 Ralph Montague
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.


#include <memoria/tables/row_table.hpp>

#include <algorithm>

namespace memoria::tables {

namespace {

std::optional<uint32_t> position_of(const std::vector<const ColumnDef*>& live, uint32_t id)
{
    for (uint32_t i = 0; i < live.size(); i++) {
        if (live[i]->id == id) {
            return i;
        }
    }
    return std::nullopt;
}

class RowTable final: public Relation {
public:
    RowTable(std::shared_ptr<const TableHeader> header, std::vector<lw::WritCtr> rows, std::vector<Order> sorted_by):
        header_(std::move(header)), rows_(std::move(rows))
    {
        schema_ = schema_of(header_);
        for (auto& o: sorted_by) {
            schema_.orders.push_back(std::move(o));
        }
        for (const auto* c: header_->row().live_columns()) {
            ids_.push_back(c->id);
        }
        for (const auto& doc: rows_) {
            const lw::Row* row = RowView::row_of(doc);
            if (!row) {
                panic("a row table's document is not a row");
            }
            row_ptrs_.push_back(row);
        }
        AccessPattern scan;
        scan.cost = double(rows_.size()) + 1;
        scan.rows = rows_.size();
        if (!schema_.orders.empty()) {
            scan.order = 0;
        }
        patterns_.push_back(scan);
    }

    const Schema& schema() const noexcept override { return schema_; }
    std::span<const AccessPattern> patterns() const noexcept override { return patterns_; }
    std::string name() const override { return "row_table(" + header_->row().name() + ")"; }

    std::unique_ptr<Cursor> open(uint32_t pattern, const Bindings& b) const override
    {
        check_bindings(pattern, b);
        return std::make_unique<Scan>(*this);
    }

private:
    class Scan final: public Cursor {
    public:
        explicit Scan(const RowTable& t): t_(t) {}

        bool next(RowBatch& out) override
        {
            out.clear();
            const auto& rt = t_.header_->row();
            while (pos_ < t_.row_ptrs_.size() && !out.full()) {
                RowView view(rt, t_.row_ptrs_[pos_++]);
                auto cells = out.append();
                for (size_t c = 0; c < t_.ids_.size(); c++) {
                    cells[c] = view.get(t_.ids_[c]);
                }
            }
            return !out.empty();
        }

    private:
        const RowTable& t_;
        size_t pos_{};
    };

    std::shared_ptr<const TableHeader> header_;
    std::vector<lw::WritCtr> rows_;
    std::vector<const lw::Row*> row_ptrs_;
    std::vector<uint32_t> ids_;
    Schema schema_;
    std::vector<AccessPattern> patterns_;
};

}

Schema schema_of(const std::shared_ptr<const TableHeader>& header)
{
    Schema s;
    s.types = header;
    const auto live = header->row().live_columns();
    for (const auto* c: live) {
        s.columns.push_back(Column{c->name, c->type, c->nullable});
    }
    auto key_of = [&](const std::vector<uint32_t>& ids) {
        ColumnSet k;
        for (auto id: ids) {
            if (auto p = position_of(live, id)) {
                k.insert(*p);
            }
            else {
                panic("key column {} of '{}' is not live", id, header->row().name());
            }
        }
        return k;
    };
    if (!header->primary_key.empty()) {
        s.keys.push_back(key_of(header->primary_key));
    }
    for (const auto& k: header->unique_keys) {
        s.keys.push_back(key_of(k));
    }
    for (const auto& o: header->orders) {
        Order order;
        for (const auto& k: o) {
            auto p = position_of(live, k.id);
            if (!p) {
                panic("order column {} of '{}' is not live", k.id, header->row().name());
            }
            order.push_back(SortKey{*p, k.desc});
        }
        s.orders.push_back(std::move(order));
    }
    return s;
}

RelationPtr row_table(std::shared_ptr<const TableHeader> header, std::vector<lw::WritCtr> rows,
                      std::vector<Order> sorted_by)
{
    return std::make_shared<RowTable>(std::move(header), std::move(rows), std::move(sorted_by));
}

}
