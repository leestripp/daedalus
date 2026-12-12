// SPDX-License-Identifier: BSL-1.0
#pragma once

#include <filesystem>
#include <iosfwd>
#include <string>

namespace icarus {

void list_chatgpt_accounts(const std::filesystem::path& settings_home, std::ostream& out);
int chatgpt_sign_in(const std::filesystem::path& settings_home,
                    const std::string& account_id, std::istream& input, std::ostream& out);
int chatgpt_sign_out(const std::filesystem::path& settings_home,
                     const std::string& account_id, std::ostream& out);

} // namespace icarus
