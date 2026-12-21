#include "test_fl_support.hpp"
#include <iostream>
using namespace memoria::proto::test;
TEST_CASE("explore shapes", "[.explore]")
{
    for (std::string pat: {"kns", "k", "n", "s", "kkkkkkkknnnnnnnnssssssss", "kn"}) {
        for (int32_t bs: {1024, 4096}) {
            Fl f(bs);
            f.append(make_elems(20000, pat));
            auto ls = f.leaf_starts();
            std::cout << pat << " bs " << bs << " height " << f.height() << " leaves " << ls.size() - 1
                      << " first leaf " << ls[1] << " second " << ls[2] - ls[1] << "\n";
        }
    }
}
