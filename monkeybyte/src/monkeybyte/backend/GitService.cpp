#include "monkeybyte/backend/GitService.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <sys/wait.h>

namespace monkeybyte {

namespace {

std::string run_command(const std::string& cmd, int& exit_code) {
    std::unique_ptr<FILE, int (*)(FILE*)> pipe(popen(cmd.c_str(), "r"), &pclose);
    if (!pipe) throw std::runtime_error("GitService: popen failed");
    std::array<char, 4096> buf{};
    std::string out;
    while (fgets(buf.data(), static_cast<int>(buf.size()), pipe.get()))
        out += buf.data();
    const int rc = pclose(pipe.release());
    exit_code = WIFEXITED(rc) ? WEXITSTATUS(rc) : -1;
    return out;
}

std::string shell_quote(std::string_view value) {
    std::string quoted = "'";
    for (const char c : value) {
        if (c == '\'')
            quoted += "'\\''";
        else
            quoted += c;
    }
    quoted += '\'';
    return quoted;
}

std::string run_git(const std::filesystem::path& dir, const std::string& args,
                    int& exit_code) {
    return run_command("git -C " + shell_quote(dir.string()) + " " + args +
                           " 2>/dev/null",
                       exit_code);
}

std::string trim(std::string s) {
    const auto not_space = [](unsigned char c) { return !std::isspace(c); };
    s.erase(s.begin(), std::find_if(s.begin(), s.end(), not_space));
    s.erase(std::find_if(s.rbegin(), s.rend(), not_space).base(), s.end());
    return s;
}

} // namespace

GitService::Status GitService::status(const std::filesystem::path& dir, bool include_branches) {
    Status st;
    int rc = 0;
    if (trim(run_git(dir, "rev-parse --is-inside-work-tree", rc)) != "true") return st; // not a repo

    st.is_repo = true;
    st.branch = trim(run_git(dir, "branch --show-current", rc));
    st.detached = st.branch.empty();
    if (st.detached)
        st.branch = trim(run_git(dir, "rev-parse --short HEAD", rc));

    if (include_branches) {
        // §Branches (2026-12-22) Full ref names avoid ambiguity with tags.
        // A symbolic remote HEAD aliases another branch, so omit it.
        std::istringstream refs(run_git(dir,
            "for-each-ref --sort=refname --format='%(refname)%09%(symref)' refs/heads refs/remotes", rc));
        st.branches_loaded = rc == 0;
        std::string ref;
        while (st.branches_loaded && std::getline(refs, ref)) {
            if (!ref.ends_with('\t')) continue;
            ref.pop_back();
            if (ref.starts_with("refs/heads/"))
                st.local_branches.push_back(ref.substr(std::string_view("refs/heads/").size()));
            else if (ref.starts_with("refs/remotes/"))
                st.remote_branches.push_back(ref.substr(std::string_view("refs/remotes/").size()));
        }
    }

    st.upstream = trim(run_git(
        dir, "rev-parse --abbrev-ref --symbolic-full-name @{upstream}", rc));
    if (rc == 0 && !st.upstream.empty()) {
        std::istringstream counts(
            run_git(dir, "rev-list --left-right --count HEAD...@{upstream}", rc));
        unsigned int ahead = 0;
        unsigned int behind = 0;
        if (rc == 0 && counts >> ahead >> behind) {
            st.ahead = ahead;
            st.behind = behind;
            st.divergence_valid = true;
        }
    } else {
        st.upstream.clear();
    }

    const std::string porcelain = run_git(dir, "status --porcelain=v1", rc);
    std::istringstream lines(porcelain);
    std::string line;
    while (std::getline(lines, line)) {
        if (line.size() < 4) continue;
        Change c;
        // porcelain: XY <path>; untracked shows as "??"
        c.status = line[0] != ' ' ? line[0] : line[1];
        c.path = trim(line.substr(3));
        if (const auto arrow = c.path.find(" -> "); arrow != std::string::npos)
            c.path = c.path.substr(arrow + 4);
        st.changes.push_back(std::move(c));
    }
    return st;
}

bool GitService::fetch_upstream(const std::filesystem::path& dir) {
    int rc = 0;
    run_git(dir, "rev-parse --verify @{upstream}", rc);
    if (rc != 0) return false;

    // Do not let an unattended UI poll ask for credentials on the controlling
    // terminal. coreutils timeout also bounds SSH/network stalls; a failed
    // fetch simply leaves the previous remote-tracking state in place.
    // Automatic maintenance is disabled because Git deliberately detaches it:
    // pclose() cannot reap that grandchild, which becomes a permanent zombie
    // under a non-reaping container PID 1 on every minute-long poll cycle.
    const std::string cmd =
        "timeout 15s env GIT_TERMINAL_PROMPT=0 SSH_ASKPASS_REQUIRE=never "
        "git -c maintenance.auto=false -c gc.auto=0 -C " +
        shell_quote(dir.string()) +
        " fetch --quiet --no-tags </dev/null 2>/dev/null";
    run_command(cmd, rc);
    return rc == 0;
}

} // namespace monkeybyte
