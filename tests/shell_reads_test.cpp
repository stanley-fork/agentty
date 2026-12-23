// shell_reads_test — which shell lines may run beside each other
// (tools::util::shell_only_reads). A wrong yes reorders a write; a wrong no
// only costs the old serial order.

#include "agtest.hpp"

#include "xibe/tool/util/shell_reads.hpp"

using xibe::tools::util::shell_only_reads;

TEST_CASE("shell lines that only look") {
    for (const char* c : {
             "ls -la", "cat a.txt b.txt", "grep -rn 'foo; rm x' src | head -5",
             "find / -name '*.conf' 2>/dev/null | wc -l", "git log --oneline -5",
             "git status --short && git diff --stat", "ls missing || echo none",
             "sed -n '10,20p' a.c", "ls src; ls include\nwc -l README.md",
             "echo \"$HOME/x\" 2>&1", "sort -u names | uniq -c", "tail -n 20 log",
             "# look around\nls", "rg -n todo src > /dev/null", "ls *.{c,h}"}) {
        CAPTURE(c);
        CHECK(shell_only_reads(c));
    }
}

TEST_CASE("shell lines that write, run or wait") {
    for (const char* c : {
             "", "# nothing", "rm -rf x", "make", "ls && make", "ls; touch x", "echo hi > out",
             "echo hi >> out", "echo hi >/dev/nullx", "echo hi &> out", "cat <<EOF\nx\nEOF",
             "echo $(rm x)", "echo \"$(rm x)\"", "echo `rm x`", "echo \"`rm x`\"", "ls &",
             "cd src && ls", "find . -name x -delete", "find . -exec rm {} +", "find . -fprint out",
             "sed -i s/a/b/ f", "sed -n 'w out' f", "sed -n 1p -i f", "sort -o out in",
             "sort -uo out in", "sort --output=out in", "uniq in out", "rg --pre ./x y",
             "git checkout .", "git -c alias.x=!rm x", "git diff --output=out", "tail -f log",
             "sleep 1; ls", "X=1 ls", "(ls)", "{ ls; }", "find . {-delete,}", "ls 'open",
             "tee out", "xargs rm", "awk 'BEGIN{system(\"x\")}'", "env rm x"}) {
        CAPTURE(c);
        CHECK_FALSE(shell_only_reads(c));
    }
}
