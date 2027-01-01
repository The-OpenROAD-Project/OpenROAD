// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Builds the masked ASSIGNEE_CANDIDATES table from CODEOWNERS and GitHub activity.

const fs = require('fs');

// Non-module labels mapped to a representative CODEOWNERS path.
const kLabelPaths = {
  'bazel': '/MODULE.bazel',
  'bazel-conversion-must': '/bazel/x',
  'docker': '/Dockerfile',
  'github_actions': '/.github/workflows/x',
  'dependencies': '/third-party/x',
  'submodules': '/third-party/x',
};

const kFallbackKey = '*';
const kCommitHistoryDays = 365;
const kCommitSampleSize = 100;
const kHistoryIssues = 100;
// Parallel API calls; well under GitHub's secondary rate limit.
const kConcurrency = 8;

// Converts a CODEOWNERS pattern into an anchored, case-insensitive RegExp.
// Supports the forms used in this repository: '*', '/dir/', '/file', and
// '/prefix*'.
function patternToRegExp(pattern) {
  if (pattern === '*') {
    return /^.*$/;
  }
  let body = pattern.replace(/[.+?^${}()|[\]\\]/g, '\\$&')
    .replace(/\*/g, '[^/]*');
  if (!body.startsWith('/')) {
    body = '(?:.*/)?' + body;
  }
  body = body.endsWith('/') ? body + '.*' : body + '(?:/.*)?';
  return new RegExp('^' + body + '$', 'i');
}

function parseCodeowners(text) {
  const rules = [];
  for (const rawLine of text.split('\n')) {
    const line = rawLine.replace(/#.*/, '').trim();
    if (!line) {
      continue;
    }
    const [pattern, ...owners] = line.split(/\s+/);
    const teams = owners
      .filter((owner) => owner.startsWith('@') && owner.includes('/'))
      .map((owner) => owner.slice(1));
    rules.push({pattern, regexp: patternToRegExp(pattern), teams});
  }
  return rules;
}

// CODEOWNERS semantics: the last matching rule wins.
function ownersForPath(rules, path) {
  let match = null;
  for (const rule of rules) {
    if (rule.regexp.test(path)) {
      match = rule;
    }
  }
  return match ? match.teams : [];
}

function resolveLabels(rules, labels) {
  const modules = new Map();
  // Optional trailing slash: submodule entries (openroad/sta) have none.
  for (const rule of rules) {
    const m = rule.pattern.match(/^\/openroad\/([^/*]+)\/?$/);
    if (m) {
      modules.set(m[1].toLowerCase(), m[1]);
    }
  }
  const resolved = {};
  for (const label of labels) {
    const module = modules.get(label.toLowerCase());
    if (module) {
      resolved[label] = {path: `/openroad/${module}/x`, module};
    } else if (kLabelPaths[label.toLowerCase()]) {
      resolved[label] = {path: kLabelPaths[label.toLowerCase()], module: null};
    }
  }
  return resolved;
}

async function mapLimit(items, limit, fn) {
  const results = new Array(items.length);
  let next = 0;
  const worker = async () => {
    while (next < items.length) {
      const i = next++;
      results[i] = await fn(items[i]);
    }
  };
  await Promise.all(Array.from({length: Math.min(limit, items.length)}, worker));
  return results;
}

// Skip unreadable teams so remaining teams still produce candidates.
async function teamMembers(github, core, teams) {
  const lists = await mapLimit(teams, kConcurrency, async (team) => {
    const [org, slug] = team.split('/');
    try {
      const list = await github.paginate(github.rest.teams.listMembersInOrg, {
        org,
        team_slug: slug,
        per_page: 100,
      });
      return list.map((user) => user.login).sort();
    } catch (err) {
      core.warning(`Skipping team ${team}: ${err.message}`);
      return [];
    }
  });
  const members = {};
  teams.forEach((team, i) => {
    members[team] = lists[i];
  });
  return members;
}

async function openAssignedCounts(github, context) {
  const counts = {};
  const issues = await github.paginate(github.rest.issues.listForRepo, {
    owner: context.repo.owner,
    repo: context.repo.repo,
    state: 'open',
    assignee: '*',
    per_page: 100,
  });
  for (const issue of issues) {
    if (issue.pull_request) {
      continue;
    }
    for (const assignee of issue.assignees || []) {
      counts[assignee.login] = (counts[assignee.login] || 0) + 1;
    }
  }
  return counts;
}

async function areaAssignedCounts(github, context, label) {
  const {data: issues} = await github.rest.issues.listForRepo({
    owner: context.repo.owner,
    repo: context.repo.repo,
    labels: label,
    state: 'all',
    sort: 'created',
    direction: 'desc',
    per_page: kHistoryIssues,
  });
  const counts = {};
  for (const issue of issues) {
    if (issue.pull_request) {
      continue;
    }
    for (const assignee of issue.assignees || []) {
      counts[assignee.login] = (counts[assignee.login] || 0) + 1;
    }
  }
  return counts;
}

async function recentCommitCounts(github, context, module, candidates) {
  const since = new Date(Date.now() - kCommitHistoryDays * 86400 * 1000);
  // Cap at one page to keep triage runs short.
  const {data: commits} = await github.rest.repos.listCommits({
    owner: context.repo.owner,
    repo: context.repo.repo,
    path: `openroad/${module}`,
    since: since.toISOString(),
    per_page: kCommitSampleSize,
  });
  const counts = {};
  for (const commit of commits) {
    // Skip merge commits; their author is the merger, not the code author.
    if ((commit.parents || []).length > 1) {
      continue;
    }
    const login = commit.author && commit.author.login;
    if (login && candidates.has(login)) {
      counts[login] = (counts[login] || 0) + 1;
    }
  }
  return counts;
}

// The assignment rule spreads work among the people who handle an area.
// The pool is the members with area_assigned above 0, else those with
// recent_commits above 0, else all of them. From the pool, the member with
// the fewest open_assigned wins; ties go to the higher area_assigned, then
// the higher recent_commits, then the login, so the pick is deterministic.
function suggestAssignee(members) {
  let pool = members.filter((m) => m.area_assigned > 0);
  if (pool.length === 0) {
    pool = members.filter((m) => m.recent_commits > 0);
  }
  if (pool.length === 0) {
    pool = members;
  }
  const best = [...pool].sort((a, b) =>
    a.open_assigned - b.open_assigned ||
    b.area_assigned - a.area_assigned ||
    b.recent_commits - a.recent_commits ||
    a.login.localeCompare(b.login))[0];
  return best ? best.login : '';
}

async function buildCandidates({github, context, core, labels, codeowners}) {
  const rules = parseCodeowners(codeowners);
  const resolved = resolveLabels(rules, labels);

  const labelTeams = {};
  for (const [label, {path}] of Object.entries(resolved)) {
    labelTeams[label] = ownersForPath(rules, path);
  }
  labelTeams[kFallbackKey] = ownersForPath(rules, '/README.md');

  const allTeams = [...new Set(rules.flatMap((rule) => rule.teams))].sort();
  const members = await teamMembers(github, core, allTeams);
  const allowed = new Set(Object.values(members).flat());
  const workload = await openAssignedCounts(github, context);

  const entries = Object.entries(labelTeams)
    .map(([label, teams]) => ({
      label,
      teams,
      module: resolved[label] ? resolved[label].module : null,
      logins: [...new Set(teams.flatMap((team) => members[team] || []))].sort(),
    }))
    .filter((entry) => entry.logins.length > 0);
  const rows = await mapLimit(entries, kConcurrency, async (entry) => {
    const assigned = entry.label === kFallbackKey ?
      {} : await areaAssignedCounts(github, context, entry.label);
    const commits = entry.module ? await recentCommitCounts(
      github, context, entry.module, new Set(entry.logins)) : {};
    const rowMembers = entry.logins.map((login) => ({
      login,
      area_assigned: assigned[login] || 0,
      open_assigned: workload[login] || 0,
      recent_commits: commits[login] || 0,
    }));
    return {
      teams: entry.teams.map((team) => team.split('/')[1]),
      suggested: suggestAssignee(rowMembers),
      members: rowMembers,
    };
  });
  const table = {};
  entries.forEach((entry, i) => {
    table[entry.label] = rows[i];
  });
  return {table, allowed: [...allowed].sort()};
}

async function repoLabels(github, context) {
  const labels = await github.paginate(github.rest.issues.listLabelsForRepo, {
    owner: context.repo.owner,
    repo: context.repo.repo,
    per_page: 100,
  });
  return labels.map((label) => label.name);
}

// Returns the logins of every CODEOWNERS team member, the only people
// triage may assign.
async function allowedAssignees({github, core}) {
  const rules = parseCodeowners(fs.readFileSync('.github/CODEOWNERS', 'utf8'));
  const teams = [...new Set(rules.flatMap((rule) => rule.teams))].sort();
  const members = await teamMembers(github, core, teams);
  return [...new Set(Object.values(members).flat())].sort();
}

module.exports = async ({github, context, core}) => {
  let json = '';
  try {
    const labels = await repoLabels(github, context);
    const codeowners = fs.readFileSync('.github/CODEOWNERS', 'utf8');
    const {table, allowed} = await buildCandidates({
      github, context, core, labels, codeowners,
    });
    json = JSON.stringify(table);
    core.info(`Assignee candidates for ${Object.keys(table).length} labels ` +
      `(${json.length} bytes), ${allowed.length} allowed assignees.`);
  } catch (err) {
    // Best effort: labeling continues without assignee candidates.
    core.warning(`Could not build assignee candidates: ${err.message}`);
  }
  // Mask team membership table before it can appear in public logs.
  if (json) {
    core.setSecret(json);
  }
  core.exportVariable('ASSIGNEE_CANDIDATES', json);
  // Plain flag passes between jobs (masked env vars do not).
  core.setOutput('built', json ? 'true' : 'false');
};

module.exports.parseCodeowners = parseCodeowners;
module.exports.ownersForPath = ownersForPath;
module.exports.resolveLabels = resolveLabels;
module.exports.buildCandidates = buildCandidates;
module.exports.allowedAssignees = allowedAssignees;
module.exports.suggestAssignee = suggestAssignee;
