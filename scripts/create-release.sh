#!/bin/bash

# Copyright (c) 2026 Tenstorrent AI ULC
# SPDX-License-Identifier: Apache-2.0

# Release automation: creates release candidates, final releases and patch
# releases of tt-system-firmware with the gh CLI. Run with --help for usage.

set -euo pipefail

RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
BLUE='\033[0;34m'
NC='\033[0m'

PROJECT_ROOT=$(cd "$(dirname "$0")"; git rev-parse --show-toplevel)
test -f "${PROJECT_ROOT}/scripts/$(basename "$0")" || { echo "cannot find project root"; exit 1; }

DRY_RUN=""

# The script checks out release branches, whose update_versions.sh may be
# older than this one. Run a copy of the current one instead. It has to live in
# scripts/ of the work tree, where update_versions.sh looks for the project root.
UPDATE_VERSIONS="$PROJECT_ROOT/scripts/.create-release-update_versions.sh"

print_status() { echo -e "${GREEN}[INFO]${NC} $1"; }
print_warning() { echo -e "${YELLOW}[WARN]${NC} $1"; }
print_error() { echo -e "${RED}[ERROR]${NC} $1" >&2; }
print_step() { echo -e "${BLUE}[STEP]${NC} $1"; }

show_help() {
    cat <<EOF
Release Automation Script

Usage:
  $0 [--dry-run] rc      REPO_URL        Create the release branch and its first RC
  $0 [--dry-run] next-rc REPO_URL vX.Y   Create the next RC on vX.Y-branch
  $0 [--dry-run] final   REPO_URL vX.Y   Create the final release from the last RC
  $0 [--dry-run] patch   REPO_URL vX.Y   Start a patch release: first RC of vX.Y.(Z+1)
  $0 tag                 REPO_URL vX.Y   Tag vX.Y-branch and publish the release
  $0 --help                              Show this help message

rc (with main at X.Y.99):
  1. Opens a PR from your fork that bumps the minor version on main
     (main becomes X.(Y+1).99)
  2. Creates vX.(Y+1)-branch from main with the version set to X.(Y+1).0-rc1
  3. Pushes the release branch and the signed tag vX.(Y+1).0-rc1

next-rc, final and patch:
  1. Cut a topic branch from vX.Y-branch and bump the version with
     update_versions.sh (update-rc, pre-release or patch-rc)
  2. Push the topic branch to your fork and open a PR against vX.Y-branch
  3. Wait for the PR to be merged. Release branches are protected, so the PR
     needs an approving review. If you stop waiting, run 'tag' once it is merged.
  4. Continue as 'tag'

tag:
  Tags the head of vX.Y-branch with the version in its VERSION file, pushes the
  signed tag, waits for the release workflow to create the draft release, and
  publishes it: RCs as pre-releases, final releases as stable releases.

Every pushed v* tag starts .github/workflows/release.yml, which builds the
release and creates a draft. Releases are immutable once published.

--dry-run makes the branches, commits and (for rc) the tag locally, and
pushes nothing.

Prerequisites:
  - gh CLI installed and authenticated
  - Git configured to sign tags (user.signingkey)
  - A fork of the repository under your GitHub account

REPO_URL must be an SSH URL, e.g. git@github.com:tenstorrent/tt-system-firmware.git
Use your fork's URL to try the process without touching the main repository.
EOF
}

# Set VERSION_MAJOR, VERSION_MINOR, PATCHLEVEL and EXTRAVERSION from a VERSION file
extract_version_info() {
    local version_file=$1
    if [[ ! -f "$version_file" ]]; then
        print_error "VERSION file not found: $version_file"
        exit 1
    fi

    VERSION_MAJOR=$(grep "VERSION_MAJOR" "$version_file" | awk '{print $3}')
    VERSION_MINOR=$(grep "VERSION_MINOR" "$version_file" | awk '{print $3}')
    PATCHLEVEL=$(grep "PATCHLEVEL" "$version_file" | awk '{print $3}')
    EXTRAVERSION=$(grep "EXTRAVERSION" "$version_file" | awk '{print $3}')
}

# Like extract_version_info, and also set VERSION_STRING to the full version,
# e.g. 19.18.0-rc1
read_version() {
    extract_version_info "$1"
    VERSION_STRING="$VERSION_MAJOR.$VERSION_MINOR.$PATCHLEVEL${EXTRAVERSION:+-$EXTRAVERSION}"
}

check_prerequisites() {
    if ! command -v gh &> /dev/null; then
        print_error "gh CLI could not be found. Please install it first."
        exit 1
    fi
    if ! gh auth status &> /dev/null; then
        print_error "gh CLI is not authenticated. Please run 'gh auth login' first."
        exit 1
    fi
    if [[ -z "$(git config user.signingkey || true)" ]]; then
        print_error "No Git signing key is configured (git config user.signingkey)."
        exit 1
    fi
    if ! git diff --quiet || ! git diff --cached --quiet; then
        print_error "The working tree has uncommitted changes. Commit or stash them first."
        exit 1
    fi
}

# Exit if TAG already exists in the repository
check_tag_is_new() {
    local tag=$1
    if git ls-remote --exit-code --tags "$REPO_URL" "refs/tags/$tag" > /dev/null; then
        print_error "Tag $tag already exists in $REPO_URL"
        exit 1
    fi
}

# Final releases take their GitHub release notes from this file. The release
# workflow fails without it, so check before tagging.
check_release_notes() {
    local commit=$1 minor_version=$2
    local notes="doc/release/release-notes-$minor_version.md"
    if ! git cat-file -e "$commit:$notes" 2> /dev/null; then
        print_error "$notes is missing on the release branch. Final releases need it."
        exit 1
    fi
}

# Push BRANCH to the user's fork and open a PR against BASE. Sets PR_URL.
open_pr() {
    local branch=$1 base=$2 title=$3 body=$4
    print_step "Pushing $branch to $FORK_URL"
    git push -u "$FORK_URL" "$branch"

    print_step "Creating PR against $base"
    PR_URL=$(gh pr create --title "$title" --body "$body" --base "$base" \
        --repo "$REPO_OWNER/$REPO_NAME" --head "$FORK_ACCOUNT:$branch")
    print_status "Created PR: $PR_URL"
}

# Wait until the PR at PR_URL is merged
wait_for_merge() {
    print_status "The PR needs an approving review before it can be merged."
    print_status "You can stop waiting with Ctrl-C and later run:"
    print_status "  $0 tag $REPO_URL $RELEASE"
    while true; do
        local state
        state=$(gh pr view "$PR_URL" --json state --jq .state)
        case "$state" in
            MERGED)
                print_status "PR merged"
                return
                ;;
            CLOSED)
                print_error "PR was closed without being merged: $PR_URL"
                exit 1
                ;;
        esac
        print_status "PR is $state. Checking again in 60 seconds..."
        sleep 60
    done
}

# Sign TAG on COMMIT and push it
push_tag() {
    local tag=$1 commit=$2
    print_step "Creating signed tag $tag on $(git log -1 --format='%h %s' "$commit")"
    git tag -s "$tag" -m "$REPO_NAME $tag" "$commit"
    print_step "Pushing tag $tag to $REPO_URL"
    git push "$REPO_URL" "refs/tags/$tag"
}

# Wait for the release workflow to create the draft release for TAG, then
# publish it after the user confirms
publish_release() {
    local tag=$1

    echo -n "Tag $tag pushed. Wait for the draft release and publish it? (y/n): "
    read -r response
    if [[ ! "$response" =~ ^[Yy]$ ]]; then
        print_warning "Not waiting. Publish the draft release from the GitHub UI when it is ready."
        exit 0
    fi

    local draft_url
    while true; do
        print_status "Checking for the draft release for $tag (this can take up to 30 minutes)..."
        if draft_url=$(gh release view "$tag" --repo "$REPO_OWNER/$REPO_NAME" \
                --json url --jq .url 2> /dev/null) && [[ -n "$draft_url" ]]; then
            print_status "Draft release found: $draft_url"
            break
        fi
        print_status "Draft release not found yet. Checking again in 60 seconds..."
        sleep 60
    done

    local publish_args=(--draft=false)
    local kind
    if [[ "$tag" == *-* ]]; then
        kind="pre-release"
        publish_args+=(--prerelease=true)
    else
        kind="stable release"
        publish_args+=(--prerelease=false)
        # A patch release of an older minor version must not become "latest"
        local latest
        latest=$(gh release view --repo "$REPO_OWNER/$REPO_NAME" --json tagName \
            --jq .tagName 2> /dev/null || true)
        if [[ -z "$latest" || "$(printf '%s\n%s\n' "$latest" "$tag" | sort -V | tail -n1)" == "$tag" ]]; then
            publish_args+=(--latest)
        else
            publish_args+=(--latest=false)
            print_status "$latest stays the latest release"
        fi
    fi

    echo "Once you publish $tag, you cannot change it. Check the draft first:"
    echo "  - The title is $tag"
    echo "  - The tag has the green 'Verified' badge"
    echo "  - CI passed on the tagged commit"
    if [[ "$kind" == "stable release" ]]; then
        echo "  - The release notes are correct"
    fi
    echo -n "Publish $tag as a $kind? (y/n): "
    read -r response
    if [[ ! "$response" =~ ^[Yy]$ ]]; then
        print_warning "Not published. Publish the draft release from the GitHub UI when ready."
        exit 0
    fi

    print_step "Publishing $tag"
    gh release edit "$tag" --repo "$REPO_OWNER/$REPO_NAME" "${publish_args[@]}"
    print_status "Published $tag as a $kind: $draft_url"
}

# rc: create the release branch from main, bump main, and tag the first RC
cmd_rc() {
    print_step "Fetching main from $REPO_URL"
    git fetch "$REPO_URL" main
    local main_commit
    main_commit=$(git rev-parse FETCH_HEAD)
    git checkout -q --detach "$main_commit"

    extract_version_info VERSION
    local major=$VERSION_MAJOR
    local minor=$((VERSION_MINOR + 1))
    local release_branch="v$major.$minor-branch"
    local post_branch="release/post-$major-$minor"

    if git ls-remote --exit-code --heads "$REPO_URL" "$release_branch" > /dev/null; then
        print_error "$release_branch already exists in $REPO_URL"
        exit 1
    fi

    print_step "Creating $post_branch to bump the version on main"
    git checkout -b "$post_branch"
    "$UPDATE_VERSIONS" post-branch
    read_version app/dmc/VERSION
    local dmc_version=$VERSION_STRING
    read_version app/smc/VERSION
    local smc_version=$VERSION_STRING
    read_version VERSION
    local main_version=$VERSION_STRING

    print_step "Creating release branch $release_branch with the first RC version"
    git checkout -b "$release_branch" "$main_commit"
    "$UPDATE_VERSIONS" rc
    read_version VERSION
    local tag="v$VERSION_STRING"
    check_tag_is_new "$tag"

    print_step "Creating signed tag $tag"
    git tag -s "$tag" -m "$REPO_NAME $tag"

    if [[ -n "$DRY_RUN" ]]; then
        print_warning "Dry run: created $post_branch, $release_branch and $tag locally; pushed nothing"
        print_warning "Clean up with: git tag -d $tag; git branch -D $post_branch $release_branch"
        exit 0
    fi

    open_pr "$post_branch" main "Post release $major.$minor" "Post release PR with version bumps:
- DMC version bumped to $dmc_version
- SMC version bumped to $smc_version
- Main version bumped to $main_version"

    print_step "Pushing $release_branch to $REPO_URL"
    git push "$REPO_URL" "$release_branch"
    print_step "Pushing tag $tag to $REPO_URL"
    git push "$REPO_URL" "refs/tags/$tag"

    print_status "Merge the main version bump PR once CI passes: $PR_URL"
    publish_release "$tag"
}

# next-rc, final, patch: bump the version on the release branch through a PR,
# then tag and publish
cmd_bump() {
    local command=$1 mode
    case "$command" in
        next-rc) mode=update-rc ;;
        final) mode=pre-release ;;
        patch) mode=patch-rc ;;
    esac

    print_step "Fetching $RELEASE_BRANCH from $REPO_URL"
    git fetch "$REPO_URL" "$RELEASE_BRANCH"
    git checkout -q --detach FETCH_HEAD

    read_version VERSION
    local current=$VERSION_STRING
    case "$command" in
        next-rc|final)
            if [[ ! "$EXTRAVERSION" =~ ^rc[0-9]+$ ]]; then
                print_error "$RELEASE_BRANCH is at $current, not a release candidate"
                exit 1
            fi
            ;;
        patch)
            if [[ -n "$EXTRAVERSION" ]]; then
                print_error "$RELEASE_BRANCH is at $current. Finish that release before starting a patch release."
                exit 1
            fi
            ;;
    esac

    "$UPDATE_VERSIONS" "$mode"
    read_version VERSION
    local tag="v$VERSION_STRING"
    check_tag_is_new "$tag"
    if [[ "$command" == final ]]; then
        check_release_notes HEAD "$VERSION_MAJOR.$VERSION_MINOR"
    fi

    local topic="version-bump-$tag"
    git checkout -b "$topic"
    print_status "Version on $topic: $current -> ${tag#v}"

    if [[ -n "$DRY_RUN" ]]; then
        print_warning "Dry run: created $topic locally; pushed nothing"
        print_warning "Clean up with: git branch -D $topic"
        exit 0
    fi

    open_pr "$topic" "$RELEASE_BRANCH" "version: update to ${tag#v}" \
        "Bump the version on $RELEASE_BRANCH from $current to ${tag#v} for $tag."
    wait_for_merge
    cmd_tag
}

# tag: tag the head of the release branch with its version and publish
cmd_tag() {
    print_step "Fetching $RELEASE_BRANCH from $REPO_URL"
    git fetch "$REPO_URL" "$RELEASE_BRANCH"
    local commit
    commit=$(git rev-parse FETCH_HEAD)

    local version_file
    version_file=$(mktemp)
    git show "$commit:VERSION" > "$version_file"
    read_version "$version_file"
    rm -f "$version_file"
    local tag="v$VERSION_STRING"
    check_tag_is_new "$tag"
    if [[ -z "$EXTRAVERSION" ]]; then
        check_release_notes "$commit" "$VERSION_MAJOR.$VERSION_MINOR"
    fi

    git log -1 --format='%h %s' "$commit"
    echo -n "Tag this commit on $RELEASE_BRANCH as $tag? (y/n): "
    local response
    read -r response
    if [[ ! "$response" =~ ^[Yy]$ ]]; then
        print_warning "Not tagged"
        exit 0
    fi

    push_tag "$tag" "$commit"
    publish_release "$tag"
}

main() {
    if [[ "${1:-}" == --dry-run ]]; then
        DRY_RUN=true
        shift
    fi

    local command=${1:-}
    case "$command" in
        --help|-h)
            show_help
            exit 0
            ;;
        rc)
            [[ $# -eq 2 ]] || { show_help; exit 1; }
            ;;
        next-rc|final|patch|tag)
            [[ $# -eq 3 ]] || { show_help; exit 1; }
            if [[ "$command" == tag && -n "$DRY_RUN" ]]; then
                print_error "tag has no dry run"
                exit 1
            fi
            RELEASE=$3
            if [[ ! "$RELEASE" =~ ^v[0-9]+\.[0-9]+$ ]]; then
                print_error "Expected a release like v19.18, not '$RELEASE'"
                exit 1
            fi
            RELEASE_BRANCH="$RELEASE-branch"
            ;;
        *)
            show_help
            exit 1
            ;;
    esac

    REPO_URL=$2
    if [[ ! "$REPO_URL" =~ ^git@github\.com:([^/]+)/(.+)\.git$ ]]; then
        print_error "Only SSH repository URLs are supported, e.g. git@github.com:owner/repo.git"
        exit 1
    fi
    REPO_OWNER="${BASH_REMATCH[1]}"
    REPO_NAME="${BASH_REMATCH[2]}"

    cd "$PROJECT_ROOT"
    check_prerequisites
    cp scripts/update_versions.sh "$UPDATE_VERSIONS"
    trap 'rm -f "$UPDATE_VERSIONS"' EXIT
    FORK_ACCOUNT=$(gh api user --jq .login)
    FORK_URL="git@github.com:$FORK_ACCOUNT/$REPO_NAME.git"

    case "$command" in
        rc) cmd_rc ;;
        next-rc|final|patch) cmd_bump "$command" ;;
        tag) cmd_tag ;;
    esac
}

# Exit on the same line: checkouts may change this file while it runs
main "$@"; exit
