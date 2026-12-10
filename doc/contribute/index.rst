.. _contribute:

==================================
Contributing to TT System Firmware
==================================

.. contents::
   :local:
   :depth: 2

.. toctree::
   :maxdepth: 2
   :hidden:

   coding_guidelines/index

Rationale
=========

With the tt-system-firmware repo, we are aiming to follow a similar development flow to the process upstream Zephyr uses for submitting changes. Zephyr's requirements on the content of PRs and commits makes code review easier, and simplifies tracing changes in the codebase.

Furthermore, having a defined set of contribution guidelines for internal developers will allow us to accept external contributions to firmware, if this is something we choose to allow in the future.

PR Guidelines
=============

The guidelines we wish to follow are summarized in `Zephyr's contributor expectations <https://docs.zephyrproject.org/latest/contribute/contributor_expectations.html#defining-smaller-prs>`_.

Key principles:

- **Make PRs with the smallest logical change possible.** For example, aim to only add one feature per PR. This eases code review, and leads to faster merges.
- **Split PRs into multiple commits where possible.** The firmware should build with each commit, but the commit may only partially enable the new feature the PR targets.

Commit Guidelines
=================

Commit message guidelines can be found in the `Zephyr Commit Message Guidelines <https://docs.zephyrproject.org/latest/contribute/guidelines.html#commit-message-guidelines>`_.

In particular:

- **Commits must contain a Signed-off-by line.** This can easily be added to a commit with ``git commit -s``, or ``git commit --amend -s`` to sign off the previous commit.
- **Commits should maintain bisectability** - the firmware for the SMC and BMC should build without warnings or errors on each commit in a PR.
- **Each commit should pass code style checks.** This means that we should avoid commits specifically fixing formatting issues - rather, resolve the issues in the original commit.

Coding Guidelines
=================

For detailed information about coding style and guidelines, please see the :doc:`coding_guidelines/index`.

Responding to Change Requests
=============================

Generally, the best way to make fixes to code in a PR is using ``git rebase``. The process is described within the `Zephyr Contribution Workflow <https://docs.zephyrproject.org/latest/contribute/guidelines.html#contribution-workflow>`_ (step 14).

To summarize:

1. Run ``git rebase -i <commit-to-fix>^``
2. Replace ``pick`` with ``edit`` in the interactive rebase editor, then exit the editor
3. Make the changes requested to the commit, then add them to the current commit with ``git add <files>`` and ``git rebase --continue``

CI for PRs From Contributors Without Write Access
=================================================

CI workflows only run on pull requests opened by users with write access to the repository. A PR from a contributor without write access therefore gets no CI results of its own. To test it, a team member pushes the contributor's branch to one of our forks and opens a mirror PR, which CI does run on.

For contributors, the flow is described in `CONTRIBUTING.md <https://github.com/tenstorrent/tt-system-firmware/blob/main/CONTRIBUTING.md>`_.

For team members creating the mirror PR:

1. Review the full diff of the original PR first. The mirror PR runs the contributor's code in our CI, including on our hardware runners, so pay particular attention to changes to workflows, scripts and build files.
2. Fetch the PR branch into a local branch:

   .. code-block:: shell

      git fetch origin pull/<pr-number>/head:mirror/<pr-number>
      git rev-parse mirror/<pr-number>

   .. note::

      Confirm that the SHA printed matches the head commit of the PR you reviewed. If the contributor has pushed since your review, review the new changes before continuing.

3. Push the branch, unmodified, to your fork:

   .. code-block:: shell

      git push <your-fork-remote> mirror/<pr-number>

4. Open a **draft** PR from that branch against ``main``, titled ``[CI mirror of #<pr-number>] <original PR title>``, with this description:

   .. code-block:: text

      CI mirror of #<pr-number> by @<contributor>.

      This PR exists only to run CI on the changes in #<pr-number>, because
      workflows do not run on PRs from users without write access. The branch
      is an unmodified copy of that PR at <head-sha>.

      - Review and comment on #<pr-number>, not here.
      - Do not merge this PR. It will be closed once #<pr-number> merges.

   Leave it as a draft: CI still runs, but no reviewers are assigned and the auto-rebase workflow leaves the branch alone, so it stays identical to the original.
5. When the contributor updates their branch, review the new changes, then repeat steps 2 and 3 with a force fetch and push to rerun CI, and update the commit in the mirror PR description:

   .. code-block:: shell

      git fetch -f origin pull/<pr-number>/head:mirror/<pr-number>
      git rev-parse mirror/<pr-number>
      git push -f <your-fork-remote> mirror/<pr-number>

Keep the contributor's commits as they are, so that authorship and ``Signed-off-by`` lines are preserved, and keep review discussion on the original PR.

CI results are recorded against the commit, so they also appear on the original PR for as long as both PRs have the same head commit. The original PR is the one that gets merged; close the mirror PR afterwards.
