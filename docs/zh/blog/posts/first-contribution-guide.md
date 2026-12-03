---
date: 2026-11-23
slug: first-contribution-guide
description: Make your first contribution to MemCache, from claiming an issue to getting your changes merged.
categories:
  - Contribution guide
tags:
  - MemCache
  - Open source contribution
  - Getting started
---

# Your first MemCache pull request

You can contribute to MemCache by fixing bugs, improving the documentation, or adding tests.

This guide covers claiming an issue, preparing your development environment, checking your changes, and following up on review.

<!-- more -->

## Find and claim an issue

Pick a task from the [issue list](https://gitcode.com/Ascend/memcache/issues). Read the description and discussion to see whether someone is already working on it.

Leave a comment asking to work on the issue. If you have a solution in mind, discuss it with the maintainers in the same comment.

Wait for a maintainer to assign the issue to you before starting work.

## Set up your development environment

You can edit documentation without an NPU. To test NPU or other hardware features, set up the corresponding hardware and software. See the [Dev Container quickstart](https://ascend-memcache.readthedocs.io/zh-cn/latest/devcontainer_quickstart/).

Fork the [MemCache repository](https://gitcode.com/Ascend/memcache) on GitCode and clone your fork locally.

The example uses `master`. Use the target branch specified in your issue.

```bash
# Clone your fork
git clone <your-fork-url>
cd memcache

# Fetch the latest upstream code
git remote add upstream https://gitcode.com/Ascend/memcache.git
git fetch upstream

# Create a working branch from master
git switch -c my-change upstream/master
```

Replace `my-change` with a branch name that describes your task.

## Make and validate your changes

Read [AGENTS.md](https://gitcode.com/Ascend/memcache/blob/master/AGENTS.md) for build, test, and coding conventions and the [C/C++ naming guide](https://gitcode.com/Ascend/memcache/blob/master/docs/zh/c_cpp_naming.md) for naming and numeric constants. Implement the changes discussed in the issue.

For code changes, run the relevant unit tests. Initialize the submodules before the first run.

```bash
git submodule update --recursive --init

# Filter by name. Replace meta_service with your test name.
bash script/run_ut.sh meta_service

# Run all unit tests and check coverage for full verification.
bash script/run_ut.sh
```

Run pre-commit checks before submitting.

```bash
pip install pre-commit
pre-commit install --install-hooks

# Check the files changed in this pull request
bash script/ci-pre-commit-pr.sh
```

For documentation changes, verify the text, commands, and links and run the applicable pre-commit checks. In your pull request, list any checks you could not run and explain why.

## Commit your changes and open a pull request

Review your changes, then commit the relevant files and push your branch to your fork.

```bash
git status
git diff
git add <file-path>
git commit -m "fix(local_service): describe the change"
git push -u origin my-change
```

Before opening your first PR, sign the CLA using the [CLA guide](https://gitcode.com/Ascend/infrastructure/blob/master/docs/cla/cla%E4%BD%BF%E7%94%A8%E6%8C%87%E5%8D%97.md).

Open the pull request on GitCode.

1. Select your working branch as the source and the upstream branch specified in the issue as the target.
2. Review the diff, link the issue in the pull request template, and describe your changes and validation results.
3. Leave **Squash Merge** enabled.

## Follow up on review

Watch the pipeline results and respond to reviewer feedback. Push any requested fixes to the same branch and resolve review threads after confirming the feedback has been addressed.

If the pull request is no longer needed, explain why and close it.
