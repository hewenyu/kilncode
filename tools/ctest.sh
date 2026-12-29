#!/bin/sh
# Kiln keeps only the final 50 lines. Preserve the exit code and the failing
# unittest names, without repeating assertion values or captured transcripts.
ctest --test-dir "$@" || {
  code=$?
  grep -E '^(FAIL|ERROR): [[:alnum:]_]+ \(' "$1/Testing/Temporary/LastTest.log" | cut -c1-160 | tail -20 >&2
  exit "$code"
}
