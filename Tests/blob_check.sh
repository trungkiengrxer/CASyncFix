#!/bin/zsh
# Static checks of the build-independent window-freeze blob (CASyncFix/freeze_blob). Run from the repository root:
#   ./Tests/blob_check.sh
set -uo pipefail
cd "${0:A:h}/.."
fail=0
check() { if eval "$2"; then echo "PASS $1"; else echo "FAIL $1"; fail=$((fail + 1)); fi; }

./CASyncFix/freeze_blob/build_blob.sh >/dev/null || { echo "FAIL build"; exit 1; }
OUT=${TMPDIR:-/tmp}/casync-freeze-blob
INC=CASyncFix/freeze_blob.inc
val() { awk -v k="$1" '$4==k {gsub(";","",$6); print $6}' $INC; }
LEN=$(val fzBlobLen)
ANCHOR=$(val fzOffAnchor)
AP_R14=$(val fzOffApplyThunkR14)
AP_RBX=$(val fzOffApplyThunkRbx)
ORIG=$(val fzOffApplyOrigInsn)
RESUME=$(val fzOffResumeJmp)
CONFIG=$(val fzOffConfig)
P374=$(val fzOffPresent374)
P388=$(val fzOffPresent388)
FT_R14=$(val fzOffFlatThunkR14)
FT_RBX=$(val fzOffFlatThunkRbx)
FR=$(val fzOffFlatResumeJmp)
FIRST=$(( 16#$(nm $OUT/blob.out | awk '$3=="_fz_anchor" {print $1}') ))
CFG_ADDR=$(( FIRST + CONFIG ))
MAX_LEN=3616   # the smallest cave in freeze_sites.hpp (25G83 to 25G332)

check "blob fits fallback caves (<= $MAX_LEN bytes, got $LEN)" "(( LEN <= MAX_LEN ))"
check "fz_anchor is byte 0" "(( ANCHOR == 0 ))"
check "no undefined symbols" "[[ -z \"\$(nm -u $OUT/blob.out)\" ]]"
check "no relocations" "[[ -z \"\$(otool -r $OUT/blob.out | tail -n +2)\" ]]"
check "only __TEXT sections" "[[ -z \"\$(otool -l $OUT/blob.out | awk '/^   segname/ && \$2 != \"__TEXT\" && \$2 != \"__PAGEZERO\" && \$2 != \"__LINKEDIT\" {print}')\" ]]"
check "apply_orig_insn sits immediately before resume_jmp" "(( ORIG + 8 == RESUME ))"
check "resume jmp placeholder is E9 00000000" "[[ \$(xxd -s \$((RESUME)) -l 5 -p $OUT/blob.bin) == e900000000 ]]"
check "default apply_orig_insn placeholder is cmpl \$0, 0xc8(%r14)" \
  "[[ \$(xxd -s \$((ORIG)) -l 8 -p $OUT/blob.bin) == 4183bec800000000 ]]"
check "config magic FCFG, mode 2, budget 6 ms, default winSpillOff -0x318" \
  "[[ \$(xxd -s \$((CONFIG)) -l 16 -p $OUT/blob.bin) == 4746434602000000808d5b0000000000 && \$(xxd -s \$((CONFIG + 24)) -l 4 -p $OUT/blob.bin) == e8fcffff ]]"

# Disassembly audit (skip _fz_config data bytes at the end of __text by truncating before CFG_ADDR).
DIS=$(otool -tv $OUT/blob.out | awk -v stop=$(printf "%016x" $CFG_ADDR) '$1 == stop {exit} {print}')

# Config fields must be read from memory at run time (volatile), never folded into code immediates.
check "config not folded into code (no 6000000 / hardcoded 25G72 offsets)" \
  "! echo \"\$DIS\" | grep -qE '0x5b8d80|0x2465a5431|0x700\(%|0x704\(%|0x710\(%|0x3e0\(%|0x10c\(%|-0x318\(%rbp'"

# Every direct call/jmp must land inside the blob (all externals go through fz_anchor + FzConfig delta).
out_of_blob=$(echo "$DIS" | while read -r a op t rest; do
  [[ $op == (callq|jmp|j[a-z]##) && $t == 0x* ]] || continue
  (( $t < FIRST || $t > FIRST + LEN )) && echo "$a $op $t"
done)
check "no direct call/jmp outside the blob" "[[ -z \"$out_of_blob\" ]]"

# Resolve all RIP-relative targets in code to verify FzConfig delta slots are read dynamically.
RIP_TARGETS=$(echo "$DIS" | awk '/^[0-9a-f]+\t/ {print $1, $0}' | while read -r addr line; do
  if [[ -n ${pending:-} ]]; then printf "0x%x\n" $(( 16#$addr + pending )); pending=; fi
  if [[ $line =~ '(-?0x[0-9a-f]+)\(%rip\)' ]]; then pending=$(( ${match[1]} )); fi
done)

cfg_slots=(
  "winSpillOff 0x18"
  "offVmRegion 0x20"
  "offVmAllocate 0x28"
  "offTaskSelf 0x38"
  "offOrigPrepare 0x48"
  "offNextVbl 0x58"
  "offSessionRef 0x80"
  "offChangeDetected 0x88"
  "offFlatOnce 0x90"
)
[[ ${FZ_FREEZE:-0} == 1 ]] && cfg_slots+=("offTime 0x30" "offAlwaysMode 0x40")   # only the window freeze reads these
[[ ${FZ_PROBE:-0} == 1 ]] && cfg_slots+=(
  "offNow 0x50"
  "offOsLogImpl 0x60"
  "offDso 0x68"
  "offDefaultLog 0x70"
  "offProbeFmt 0x78"
)
for pair in $cfg_slots; do
  set -- ${=pair}
  target=$(printf "0x%x" $(( CFG_ADDR + $2 )))
  check "FzConfig.$1 (+$2) read at runtime ($target)" "echo \"\$RIP_TARGETS\" | grep -qx \"$target\""
done

# Production build (FZ_PROBE=0) must never reference _os_log_impl slot (+0x60).
OSLOG_TARGET=$(printf "0x%x" $(( CFG_ADDR + 0x60 )))
check "production build does not log (FZ_PROBE=0 skips offOsLogImpl)" \
  "[[ \${FZ_PROBE:-0} == 1 ]] || ! echo \"\$RIP_TARGETS\" | grep -qx \"$OSLOG_TARGET\""

# Apply thunks: both %r14 and %rbx entry points exist and preserve red zone + flags + rdi before setting arg0.
check "apply_thunk_r14 entry: lea -0x80(%rsp), pushfq, push %rdi, mov %r14,%rdi" \
  "[[ \$(xxd -s \$((AP_R14)) -l 10 -p $OUT/blob.bin) == 488d6424809c574c89f7 ]]"
check "apply_thunk_rbx entry: lea -0x80(%rsp), pushfq, push %rdi, mov %rbx,%rdi" \
  "[[ \$(xxd -s \$((AP_RBX)) -l 10 -p $OUT/blob.bin) == 488d6424809c574889df ]]"

# Present thunks: sub $8,%rsp; <arg setup>; callq <C function>; add $8,%rsp; ret
check "present374 thunk: sub rsp; mov \$374,%edi; callq; add rsp; ret" \
  "[[ \$(xxd -s \$((P374)) -l 9 -p $OUT/blob.bin) == 4883ec08bf76010000 && \$(xxd -s \$((P374 + 9)) -l 1 -p $OUT/blob.bin) == e8 && \$(xxd -s \$((P374 + 14)) -l 5 -p $OUT/blob.bin) == 4883c408c3 ]]"
check "present388 thunk: sub rsp; mov %r14,%rdi; callq; add rsp; ret" \
  "[[ \$(xxd -s \$((P388)) -l 7 -p $OUT/blob.bin) == 4883ec084c89f7 && \$(xxd -s \$((P388 + 7)) -l 1 -p $OUT/blob.bin) == e8 && \$(xxd -s \$((P388 + 12)) -l 5 -p $OUT/blob.bin) == 4883c408c3 ]]"

# Flat thunks: both %r14 and %rbx entry points, then cmpq $-1, (%rax) (48 83 38 ff) right before E9 resume placeholder.
check "flat_thunk_r14 entry: mov %r14,%rdi; jmp" \
  "[[ \$(xxd -s \$((FT_R14)) -l 3 -p $OUT/blob.bin) == 4c89f7 ]]"
check "flat_thunk_rbx entry: mov %rbx,%rdi" \
  "[[ \$(xxd -s \$((FT_RBX)) -l 3 -p $OUT/blob.bin) == 4889df ]]"
check "flat thunk re-executes cmpq \$-1, (%rax) right before resume jmp" \
  "[[ \$(xxd -s \$((FR - 4)) -l 4 -p $OUT/blob.bin) == 488338ff ]]"
check "flat resume jmp placeholder is E9 00000000" \
  "[[ \$(xxd -s \$((FR)) -l 5 -p $OUT/blob.bin) == e900000000 ]]"

echo
(( fail == 0 )) && echo "ALL PASS" || echo "$fail FAILED"
exit $(( fail != 0 ))
