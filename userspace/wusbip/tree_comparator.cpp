/*
 * Copyright (c) 2024-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "tree_comparator.h"
#include "device_columns.h"
#include "wxutils.h"
#include "utils.h"

#include <limits>

namespace
{

using namespace usbip;

/*
 * @param busid hub-port[.port]...
 */
auto parse_busid(_In_ const wxString &busid)
{
        std::vector<int> v;

        if (busid.length() < 3) { // "1-1"
                return v;
        }

        v.reserve(4);

        int val{};
        bool has_val{};
        auto sep = L'-';

        for (auto ch : busid) {
                if (usbip::isdigit(ch)) {
                        auto digit = ch - L'0';
                        auto lval = 10LL*val + digit;
                        if (lval > std::numeric_limits<int>::max()) {
                                v.clear();
                                return v;
                        }
                        val = static_cast<int>(lval);
                        has_val = true;
                } else if (ch == sep && has_val) {
                        v.push_back(val);
                        val = 0;
                        has_val = false;
                        sep = L'.';
                } else {
                        v.clear();
                        return v;
                }
        }

        if (has_val && sep == L'.') {
                v.push_back(val);
        } else {
                v.clear();
        }

        return v;
}

} // namespace


int TreeListItemComparator::Compare(
        wxTreeListCtrl *tree, unsigned int column, wxTreeListItem first, wxTreeListItem second)
{
        auto &left = tree->GetItemText(first, column);
        auto &right = tree->GetItemText(second, column);

        if (column == COL_BUSID && tree->GetItemParent(first) != tree->GetRootItem()) {
                auto a = parse_busid(left);
                auto b = parse_busid(right);

                if (a.empty() != b.empty()) {
                        return a.empty() ? 1 : -1;
                }
                if (!a.empty()) {
                        if (auto ret = a <=> b; ret != 0) {
                                return ret < 0 ? -1 : 1;
                        }
                }
        } else if (column == COL_SPEED) {
                auto a = get_speed_val(left);
                auto b = get_speed_val(right);

                if (a.has_value() != b.has_value()) {
                        return a ? -1 : 1;
                }
                if (a) {
                        if (auto ret = *a <=> *b; ret != 0) {
                                return ret < 0 ? -1 : 1;
                        }
                }
        }

        return left.Cmp(right);
}
