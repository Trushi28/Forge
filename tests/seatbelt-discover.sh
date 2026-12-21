#!/bin/bash
# macOS only: find what Forge's Seatbelt profile (core/sandbox.c) is missing.
# Each round runs a program under the profile exactly as Forge does; if it
# fails, the denial macOS logged for it is read, a rule allowing just that is
# added, and the program is run again (at most 15 rounds). At the end it
# prints the rules each program needed. The rules are only printed: they are
# copied into core/sandbox.c by hand, after looking at each one.
set -u
cd "$(dirname "$0")/.."

printf '#include "%s/core/sandbox.c"\nint main(void) { fputs(SEATBELT_PROFILE, stdout); return 0; }\n' \
  "$PWD" > /tmp/forge-profile.c
cc -D_DARWIN_C_SOURCE -Icore -w -o /tmp/forge-profile /tmp/forge-profile.c || exit 1
/tmp/forge-profile > /tmp/forge.sb
echo "--- profile under test"
cat /tmp/forge.sb

# A small worker: reads stdin, writes stdout, writes its temp folder.
cat > /tmp/forge-hello.c <<'EOF'
#include <stdio.h>
#include <stdlib.h>
int main(void) {
  char path[1024], line[64];
  const char *t = getenv("TMPDIR");
  snprintf(path, sizeof path, "%s/x", t ? t : "/tmp");
  FILE *f = fopen(path, "w");
  if (!f) return 3;
  fputs("x", f);
  fclose(f);
  if (fgets(line, sizeof line, stdin)) fputs(line, stdout);
  return 0;
}
EOF
cc -O2 -o /tmp/forge-hello /tmp/forge-hello.c || exit 1

T=$(mktemp -d)
T=$(cd "$T" && pwd -P)

for prog in /usr/bin/true /tmp/forge-hello; do
  P="$(cd "$(dirname "$prog")" && pwd -P)/$(basename "$prog")"
  name=$(basename "$P")
  extra=""
  echo "=== $P"
  for round in $(seq 1 15); do
    start=$(date '+%Y-%m-%d %H:%M:%S')
    echo hi | env -i HOME="$T" TMPDIR="$T/" PATH=/usr/bin:/bin \
      sandbox-exec -D TMP="$T" -D WORKER="$P" -p "$(cat /tmp/forge.sb)$extra" "$P" \
      > /tmp/forge-out 2> /tmp/forge-err
    rc=$?
    if [ "$rc" -eq 0 ]; then
      echo "round $round: runs (output: $(head -c 80 /tmp/forge-out))"
      break
    fi
    sleep 2   # the log lags a little
    deny=$(log show --start "$start" --style compact --predicate 'eventMessage CONTAINS "Sandbox: "' 2>/dev/null |
           grep -E "Sandbox: ($name|sandbox-exec)\([0-9]+\) deny" | grep -o 'deny([0-9]*) .*' | head -1)
    echo "round $round: exit $rc, stderr: $(head -c 200 /tmp/forge-err | tr '\n' ' '), denied: ${deny:-nothing logged}"
    [ -z "$deny" ] && break
    op=$(echo "$deny" | awk '{print $2}')
    arg=$(echo "$deny" | cut -d' ' -f3-)
    case "$op" in
      file-*)      rule="(allow $op (literal \"$arg\"))" ;;
      mach-lookup) rule="(allow mach-lookup (global-name \"$arg\"))" ;;
      *)           rule="(allow $op)" ;;
    esac
    echo "  + $rule"
    extra="$extra
$rule"
  done
  echo "rules $name needed beyond the profile:${extra:- none}"
done
rm -rf "$T"
