// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Adds module labels to pull requests from changed paths under openroad/.

const kMaxModuleLabels = 5;
// GitHub's pulls.listFiles endpoint returns at most 3,000 files per PR.
const kGitHubMaxPullFiles = 3000;

// Directories that share a team label in CODEOWNERS instead of their own label.
const kModuleAliases = new Map([
  ['drc', 'drt'],
]);

function moduleKeyForPath(filePath) {
  if (typeof filePath !== 'string' || !filePath) {
    return null;
  }
  if (filePath === 'openroad/sta') {
    return 'sta';
  }
  const match = filePath.match(/^openroad\/([^/]+)\//);
  return match ? match[1] : null;
}

function selectModuleLabels(files, repoLabels, validModules) {
  const validSet = new Set(
    [...validModules].map((name) => String(name).toLowerCase()),
  );
  const labelByLower = new Map();
  for (const label of repoLabels) {
    labelByLower.set(String(label).toLowerCase(), String(label));
  }

  const touchedModules = new Set();
  const matchedLabels = new Set();
  for (const entry of files) {
    for (const filePath of [entry.filename, entry.previous_filename]) {
      const key = moduleKeyForPath(filePath);
      if (!key) {
        continue;
      }
      const lower = key.toLowerCase();
      if (!validSet.has(lower)) {
        continue;
      }
      const alias = kModuleAliases.get(lower);
      const aliasLower = alias ? alias.toLowerCase() : null;
      const directLabel = labelByLower.get(lower);
      const canonicalLabel = directLabel ||
        (aliasLower ? labelByLower.get(aliasLower) : null);
      // Merge aliased directories (e.g. drc -> drt) when they share one label.
      touchedModules.add(directLabel ? lower : (aliasLower || lower));
      if (canonicalLabel) {
        matchedLabels.add(canonicalLabel);
      }
    }
  }

  if (touchedModules.size > kMaxModuleLabels) {
    return {labels: [], skipped: true, matchedCount: touchedModules.size};
  }
  return {labels: [...matchedLabels].sort(), skipped: false};
}

module.exports = async ({github, context, core}) => {
  const prNumber = context.payload.pull_request &&
    context.payload.pull_request.number;
  if (!prNumber) {
    core.warning('No pull_request number in event payload; skipping module labels.');
    return [];
  }

  const {owner, repo} = context.repo;
  const {data: pullRequest} = await github.rest.pulls.get({
    owner,
    repo,
    pull_number: prNumber,
  });

  if (typeof pullRequest.changed_files === 'number' &&
      pullRequest.changed_files > kGitHubMaxPullFiles) {
    core.info(`PR #${prNumber} changes ${pullRequest.changed_files} files ` +
      `(exceeds GitHub's ${kGitHubMaxPullFiles}-file listing limit); ` +
      'skipping automatic module labels.');
    return [];
  }

  const baseSha = pullRequest.base && pullRequest.base.sha;
  if (!baseSha) {
    core.warning(`PR #${prNumber}: missing base SHA; skipping module labels.`);
    return [];
  }

  const [files, repoLabelObjs, treeResponse] = await Promise.all([
    github.paginate(github.rest.pulls.listFiles, {
      owner,
      repo,
      pull_number: prNumber,
      per_page: 100,
    }),
    github.paginate(github.rest.issues.listLabelsForRepo, {
      owner,
      repo,
      per_page: 100,
    }),
    github.rest.git.getTree({
      owner,
      repo,
      tree_sha: `${baseSha}:openroad`,
    }).catch((err) => {
      if (err && err.status === 404) {
        return null;
      }
      throw err;
    }),
  ]);

  if (!treeResponse) {
    core.info(`PR #${prNumber}: base commit has no openroad/ tree; ` +
      'skipping automatic module labels.');
    return [];
  }
  const openroadTree = treeResponse.data;

  if (typeof pullRequest.changed_files === 'number' &&
      files.length < pullRequest.changed_files) {
    core.info(`PR #${prNumber}: listed ${files.length} of ` +
      `${pullRequest.changed_files} changed files; skipping automatic module labels.`);
    return [];
  }

  // Only directories and submodules present on the trusted base commit count as
  // modules, preventing PRs from selecting non-module labels via new folders.
  const validModules = (openroadTree.tree || [])
    .filter((entry) => entry.type === 'tree' || entry.type === 'commit')
    .map((entry) => entry.path);
  const repoLabels = repoLabelObjs.map((label) => label.name);
  const selection = selectModuleLabels(files, repoLabels, validModules);
  if (selection.skipped) {
    core.info(`PR #${prNumber} touches ${selection.matchedCount} modules ` +
      `(limit ${kMaxModuleLabels}); skipping automatic module labels.`);
    return [];
  }

  const existing = new Set(
    (pullRequest.labels || []).map((label) => String(label.name || label).toLowerCase()),
  );
  const toAdd = selection.labels.filter((label) => !existing.has(label.toLowerCase()));
  if (toAdd.length === 0) {
    core.info(`PR #${prNumber}: no new module labels to add.`);
    return [];
  }

  await github.rest.issues.addLabels({
    owner,
    repo,
    issue_number: prNumber,
    labels: toAdd,
  });
  core.info(`PR #${prNumber}: added module labels: ${toAdd.join(', ')}.`);
  return toAdd;
};

module.exports.kMaxModuleLabels = kMaxModuleLabels;
module.exports.kGitHubMaxPullFiles = kGitHubMaxPullFiles;
module.exports.selectModuleLabels = selectModuleLabels;
