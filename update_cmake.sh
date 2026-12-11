#!/usr/bin/env bash
# Apply the TSX integration to the surrounding Ceph checkout.
set -euo pipefail
if [[ "${1:-}" == -h || "${1:-}" == --help ]]; then
  echo "Usage: bash update_cmake.sh"
  exit 0
fi
[[ $# == 0 ]] || { echo "Expected no arguments" >&2; exit 2; }

tsx=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
ceph=$(cd "$tsx/../../.." && pwd)
[[ $(git -C "$ceph" rev-parse HEAD) == 6b0e988052ec84cf2d4a54ff9bbbc5e720b621ad ]] || {
  echo "Use official Ceph v18.2.7 with TSX in src/erasure-code/tsx" >&2; exit 1;
}
patch=$tsx/ceph-v18.2.7.patch

# Restore exact versions from former TSX integrations during migration.
declare -Ar legacy_blobs=(
  [cmake/modules/BuildBoost.cmake]=15d722452c79c59afdc579b36ffd630836f45513
  [src/erasure-code/ErasureCode.cc]=19cb660381fdd6fc7719a6992ffd0bd9fb639dec
  [src/test/erasure-code/ceph_erasure_code_benchmark.cc]=181757ff7b88f2386d5cc7fedc5218d853ca48d5
  [src/test/erasure-code/ceph_erasure_code_benchmark.h]=1e17f76e9221be59170fff32d7801d58ea7271b9
)
restore=()
for file in "${!legacy_blobs[@]}"; do
  current=$(git -C "$ceph" hash-object --no-filters -- "$file")
  upstream=$(git -C "$ceph" rev-parse "HEAD:$file")
  if [[ "$current" == "$upstream" ]]; then
    continue
  fi
  if [[ "$current" != "${legacy_blobs[$file]}" ]] ||
     ! git -C "$ceph" diff --cached --quiet -- "$file"; then
    echo "Cannot restore $file because it has changes beyond the old TSX integration" >&2
    exit 1
  fi
  restore+=("$file")
done

# Check the CMake patch before restoring any legacy files.
integration_file=src/erasure-code/CMakeLists.txt
if ! git -C "$ceph" apply --reverse --check "$patch" 2>/dev/null; then
  if ! git -C "$ceph" diff --cached --quiet -- "$integration_file"; then
    echo "Cannot patch $integration_file because it has staged changes" >&2
    exit 1
  fi
  git -C "$ceph" apply --check "$patch"
  git -C "$ceph" apply "$patch"
fi
if ((${#restore[@]})); then
  git -C "$ceph" restore --source=HEAD --worktree -- "${restore[@]}"
  printf 'Restored official Ceph file %s\n' "${restore[@]}"
fi
echo "Ceph v18.2.7 TSX integration ready"
