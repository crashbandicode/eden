// SPDX-License-Identifier: GPL-3.0-or-later
// Standalone probe; compile with -I src. Checks the user base the game's birthday parser reads.
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>

#include "core/hle/service/acc/online_cached_account_info.h"

int main() {
    using Service::Account::OnlineCachedAccountInfo;
    int failures{};
    const auto check = [&failures](bool ok, const char* what) {
        if (!ok) {
            ++failures;
            std::cerr << "FAIL: " << what << '\n';
        }
    };

    check(OnlineCachedAccountInfo.size() == 0x68, "size is 0x68");
    const std::string birthday(reinterpret_cast<const char*>(OnlineCachedAccountInfo.data()));
    check(birthday == "2000-01-01", "birthday at offset zero");

    // What SSBU does: split at two '-' with substr; an empty date throws std::out_of_range.
    try {
        const auto first = birthday.find('-');
        const auto second = birthday.find('-', first + 1);
        const auto year = std::stoi(birthday.substr(0, first));
        const auto month = std::stoi(birthday.substr(first + 1, second - first - 1));
        const auto day = std::stoi(birthday.substr(second + 1));
        check(year == 2000 && month == 1 && day == 1, "birthday parses as 2000-01-01");
    } catch (const std::exception&) {
        check(false, "birthday split does not throw");
    }

    bool rest_zero = true;
    for (std::size_t i = sizeof("2000-01-01"); i < OnlineCachedAccountInfo.size(); ++i) {
        rest_zero = rest_zero && OnlineCachedAccountInfo[i] == 0;
    }
    check(rest_zero, "no country or other account data after the date");

    std::cout << (failures == 0 ? "PASS" : "FAIL") << " online_cached_account_info\n";
    return failures == 0 ? 0 : 1;
}
