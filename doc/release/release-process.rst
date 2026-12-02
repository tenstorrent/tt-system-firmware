.. _ttzp_release_process:

Release Process
###############

This page is for Release Managers. It describes how to create Tenstorrent firmware releases.

Overview
********

1. Run ``scripts/create-release-candidate.sh`` to create the release branch, bump main to the next
   minor version, and tag and publish the first RC.
2. Announce the RC and start qualification testing with the qualification team.
3. Backport critical fixes to the release branch and create new RCs until one is validated.
4. Tag and publish the final release, then announce it.

Fixes on top of a published release ship as a patch release (``vX.Y.Z`` with ``Z > 0``) from the
same release branch. See `Patch Releases`_.

Prerequisites
*************

* The `GitHub CLI <https://github.com/cli/cli#installation>`_ is installed and authenticated
  (``gh auth status``).
* Git can make signed tags. Run ``git config --global user.signingkey`` to check that a key is
  set. ``gh ssh-key list`` must list that key with type ``signing``. If it does not, first run
  ``gh auth refresh -h github.com -s admin:ssh_signing_key``. GitHub shows a "Verified" badge for
  tags signed with that key.

Creating the First RC
*********************

.. code-block:: shell

   ./scripts/create-release-candidate.sh git@github.com:tenstorrent/tt-system-firmware.git

The script:

* opens a PR that bumps main to the next minor version (merge it once CI passes)
* creates and pushes ``vX.Y-branch`` with the version set to ``X.Y.0-rc1``
* pushes the signed tag ``vX.Y.0-rc1``, which starts the release workflow
* waits for the draft release, then asks you to confirm it before publishing it as a
  pre-release

Before you confirm, check that the tag shows the green "Verified" badge and that CI passed.
Releases are immutable, so you cannot edit a release after it is published.

Use ``--dry-run`` to create the branches and tags locally without pushing anything.

Backports
*********

.. note::

   Every change on the release branch, except version bumps, must also be on main.

The release branch takes critical fixes, documentation updates, and features that the release
manager and qualification team approve. Any change other than documentation needs a new RC.

Release branches are protected: every change goes through a PR. Work on a topic branch in your
fork. Name it ``<topic>-vX.Y``, not ``vX.Y-<topic>``. Make the PR's base the release branch:

.. code-block:: shell

   git fetch upstream
   git checkout -b <topic>-vX.Y upstream/vX.Y-branch
   # ... commit changes ...
   git push -u origin <topic>-vX.Y
   gh pr create --base vX.Y-branch --repo tenstorrent/tt-system-firmware

Tags are not protected. Push signed tags directly, but only on commits that are already merged
to the release branch.

Additional RCs and the Final Release
************************************

After the first RC, each new RC and the final release follow the same steps. Only the
``update_versions.sh`` command and the tag change:

.. list-table::
   :header-rows: 1

   * - Release
     - Version command
     - Tag
   * - Next RC
     - ``update-rc``
     - ``vX.Y.Z-rcN``
   * - Final
     - ``pre-release``
     - ``vX.Y.Z``

1. On a topic branch cut from the release branch, run ``./scripts/update_versions.sh <command>``.
   It commits to the current branch. Open a PR against the release branch and merge it once CI
   passes.
2. Tag the merge commit and push the tag:

   .. code-block:: shell

      git checkout vX.Y-branch && git pull upstream vX.Y-branch
      git tag -s <tag> -m "tt-system-firmware <tag>"
      git push upstream <tag>

3. The tag push starts ``.github/workflows/release.yml``, which builds the artifacts and creates a
   draft pre-release. On `GitHub Releases <https://github.com/tenstorrent/tt-system-firmware/releases>`_,
   check that the tag shows the "Verified" badge, then:

   * **RC:** publish it as a pre-release.
   * **Final:** uncheck "Set as a pre-release", check "Set as the latest release", and paste
     ``doc/release/release-notes-X.Y.md`` into the release notes. Then publish.

4. Announce the release in internal channels with a link to the release page. For RCs, also link
   the draft release notes.

Patch Releases
**************

A patch release delivers fixes from the existing release branch without picking up new work from
main. For example, ``v19.17.1`` comes from ``v19.17-branch``.

1. Backport the fixes as described in `Backports`_.
2. Follow `Additional RCs and the Final Release`_, but use ``update_versions.sh patch-rc`` for the
   first RC. It bumps PATCHLEVEL and sets ``rc1``, for example ``v19.17.1-rc1``. Later RCs and the
   final release use the commands in the table above.
3. In the GitHub release notes, say that this is a patch release on top of the previous version.
