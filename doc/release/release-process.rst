.. _ttzp_release_process:

Release Process
###############

This page is for Release Managers. It describes how to create Tenstorrent firmware releases.

Overview
********

1. Create the release branch, bump main to the next minor version, and tag and publish the first RC.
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

Creating a Release
******************

``scripts/create-release.sh`` handles every step of a release. Pass it the step and the
repository, and for every step after the first RC, the release:

.. code-block:: shell

   ./scripts/create-release.sh <step> git@github.com:tenstorrent/tt-system-firmware.git [vX.Y]

.. list-table::
   :header-rows: 1

   * - Step
     - Command
     - Tag created
   * - First RC
     - ``rc``
     - ``vX.Y.0-rc1``
   * - Next RC
     - ``next-rc vX.Y``
     - ``vX.Y.Z-rcN``
   * - Final release
     - ``final vX.Y``
     - ``vX.Y.Z``
   * - First patch RC
     - ``patch vX.Y``
     - ``vX.Y.(Z+1)-rc1``

``rc`` creates ``vX.Y-branch`` from main at ``X.Y.0-rc1`` and pushes it with the signed tag. It
also opens a PR from your fork that bumps main to the next minor version. Merge that PR once CI
passes.

The other steps change the version on the protected release branch, so they open a PR from your
fork against ``vX.Y-branch`` and wait for it to be merged. The PR needs an approving review. If
you stop the script while it waits, run the ``tag`` step once the PR is merged:

.. code-block:: shell

   ./scripts/create-release.sh tag git@github.com:tenstorrent/tt-system-firmware.git vX.Y

The script then tags the release branch with its version, pushes the signed tag and waits for
``.github/workflows/release.yml`` to create the draft release. Before you let it publish, check
that the tag shows the green "Verified" badge and that CI passed. Releases are immutable, so you
cannot edit a release after it is published.

* **RCs** are published as pre-releases.
* **Final releases** are published as stable releases, with
  ``doc/release/release-notes-X.Y.md`` as the release notes. The script stops before the PR if
  that file is missing.

Announce each release in internal channels with a link to the release page. For RCs, also link
the draft release notes.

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

Patch Releases
**************

A patch release delivers fixes from the existing release branch without picking up new work from
main. For example, ``v19.17.1`` comes from ``v19.17-branch``.

1. Backport the fixes as described in `Backports`_.
2. Run the ``patch`` step to create the first RC, for example ``v19.17.1-rc1``. Then use
   ``next-rc`` and ``final`` as for any release.
3. Add a note to the release notes that this is a patch release on top of the previous version.
   The final patch release does not become GitHub's latest release if a newer minor release
   exists.
