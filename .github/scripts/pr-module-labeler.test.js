// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

const test = require('node:test');
const assert = require('node:assert/strict');

const runLabeler = require('./pr-module-labeler.js');
const {selectModuleLabels, kMaxModuleLabels, kGitHubMaxPullFiles} = runLabeler;

const kSampleRepoLabels = [
  'Ready To Sync Public',
  'Stale',
  'ant',
  'autofix',
  'bazel',
  'bug',
  'cgt',
  'cts',
  'dbSta',
  'dpl',
  'drt',
  'gpl',
  'grt',
  'ifp',
  'odb',
  'pad',
  'pdn',
  'psm',
  'ram',
  'rcx',
  'rsz',
  'size/M',
  'sta',
  'utl',
  'web',
];

const kBaseModules = [
  'ant',
  'cgt',
  'cts',
  'dbSta',
  'dpl',
  'drc',
  'drt',
  'exa',
  'fsv',
  'gpl',
  'grt',
  'ifp',
  'odb',
  'pad',
  'pdn',
  'psm',
  'ram',
  'rcx',
  'rsz',
  'sta',
  'tst',
  'utl',
  'web',
];

test('maps openroad/<module>/ files to exact repo label casing', () => {
  const res = selectModuleLabels(
    [
      {filename: 'openroad/drt/src/dr/FlexDR.cpp'},
      {filename: 'openroad/dbSta/src/dbSta.cc'},
      {filename: 'openroad/psm/src/pdnsim.cpp'},
      {filename: 'openroad/ifp/test/init_floorplan1.tcl'},
    ],
    kSampleRepoLabels,
    kBaseModules,
  );
  assert.deepEqual(res, {
    labels: ['dbSta', 'drt', 'ifp', 'psm'],
    skipped: false,
  });
});

test('maps openroad/drc/ to drt when no drc label exists, and prefers drc if created', () => {
  const withoutDrc = selectModuleLabels(
    [{filename: 'openroad/drc/src/gc.cpp'}],
    kSampleRepoLabels,
    kBaseModules,
  );
  assert.deepEqual(withoutDrc, {labels: ['drt'], skipped: false});

  const withDrc = selectModuleLabels(
    [{filename: 'openroad/drc/src/gc.cpp'}],
    [...kSampleRepoLabels, 'drc'],
    kBaseModules,
  );
  assert.deepEqual(withDrc, {labels: ['drc'], skipped: false});
});

test('maps openroad/sta submodule path with or without trailing files', () => {
  const submodule = selectModuleLabels(
    [{filename: 'openroad/sta'}],
    kSampleRepoLabels,
    kBaseModules,
  );
  assert.deepEqual(submodule, {labels: ['sta'], skipped: false});

  const nested = selectModuleLabels(
    [{filename: 'openroad/sta/search/Sta.cc'}],
    kSampleRepoLabels,
    kBaseModules,
  );
  assert.deepEqual(nested, {labels: ['sta'], skipped: false});
});

test('rejects non-module directories that match workflow or triage labels', () => {
  const res = selectModuleLabels(
    [
      {filename: 'openroad/autofix/evil.cc'},
      {filename: 'openroad/bug/evil.cc'},
      {filename: 'openroad/Stale/evil.cc'},
      {filename: 'openroad/Ready To Sync Public/evil.cc'},
      {filename: 'openroad/constructor/evil.cc'},
    ],
    kSampleRepoLabels,
    kBaseModules,
  );
  assert.deepEqual(res, {labels: [], skipped: false});
});

test('ignores root openroad files, non-module paths, and modules without repo labels', () => {
  const res = selectModuleLabels(
    [
      {filename: 'openroad/OpenRoad.cc'},
      {filename: 'openroad/Main.cc'},
      {filename: 'openroad/exa/src/example.cc'},
      {filename: 'openroad/fsv/src/solver.cc'},
      {filename: 'openroad/tst/src/helper.cc'},
      {filename: 'docs/index.md'},
      {filename: '.github/workflows/pr-labeler.yml'},
      {filename: 'MODULE.bazel'},
    ],
    kSampleRepoLabels,
    kBaseModules,
  );
  assert.deepEqual(res, {labels: [], skipped: false});
});

test('includes previous_filename on renamed files across modules', () => {
  const res = selectModuleLabels(
    [
      {
        filename: 'openroad/pad/src/Pad.cc',
        previous_filename: 'openroad/pdn/src/Pad.cc',
      },
    ],
    kSampleRepoLabels,
    kBaseModules,
  );
  assert.deepEqual(res, {labels: ['pad', 'pdn'], skipped: false});
});

test('applies labels at exactly kMaxModuleLabels modules and deduplicates drc with drt', () => {
  assert.equal(kMaxModuleLabels, 5);
  const files = [
    'openroad/ant/a.cc',
    'openroad/cgt/a.cc',
    'openroad/cts/a.cc',
    'openroad/drc/a.cc',
    'openroad/drt/a.cc',
    'openroad/gpl/a.cc',
  ].map((filename) => ({filename}));
  const res = selectModuleLabels(files, kSampleRepoLabels, kBaseModules);
  assert.deepEqual(res, {
    labels: ['ant', 'cgt', 'cts', 'drt', 'gpl'],
    skipped: false,
  });
});

test('skips module labels when more than kMaxModuleLabels modules are touched, including unlabeled modules', () => {
  const files = [
    'openroad/ant/a.cc',
    'openroad/cgt/a.cc',
    'openroad/cts/a.cc',
    'openroad/drt/a.cc',
    'openroad/gpl/a.cc',
    'openroad/exa/a.cc',
  ].map((filename) => ({filename}));
  const res = selectModuleLabels(files, kSampleRepoLabels, kBaseModules);
  assert.equal(res.skipped, true);
  assert.deepEqual(res.labels, []);
  assert.equal(res.matchedCount, 6);
});

function makeMockGithub({
  files = [],
  existingLabels = [],
  changedFiles = files.length,
  baseSha = 'a'.repeat(40),
  treeEntries = kBaseModules.map((path) => ({
    path,
    type: path === 'sta' ? 'commit' : 'tree',
  })),
  recorded = {},
}) {
  const github = {
    paginate: async (fn, params) => {
      if (fn === github.rest.pulls.listFiles) {
        recorded.listFiles = params;
        return files;
      }
      if (fn === github.rest.issues.listLabelsForRepo) {
        recorded.listLabels = params;
        return kSampleRepoLabels.map((name) => ({name}));
      }
      throw new Error('unexpected paginate fn');
    },
    rest: {
      pulls: {
        listFiles: Symbol('listFiles'),
        get: async (params) => {
          recorded.pullsGet = params;
          return {
            data: {
              changed_files: changedFiles,
              base: {sha: baseSha},
              labels: existingLabels.map((name) => ({name})),
            },
          };
        },
      },
      git: {
        getTree: async (params) => {
          recorded.getTree = params;
          return {data: {tree: treeEntries}};
        },
      },
      issues: {
        listLabelsForRepo: Symbol('listLabelsForRepo'),
        addLabels: async (params) => {
          recorded.added = recorded.added || [];
          recorded.added.push(params);
        },
      },
    },
  };
  return github;
}

test('workflow entrypoint adds only missing labels from trusted base modules and passes expected API args', async () => {
  const recorded = {};
  const baseSha = 'b'.repeat(40);
  const github = makeMockGithub({
    files: [
      {filename: 'openroad/drt/src/a.cc'},
      {filename: 'openroad/psm/src/b.cc'},
      {filename: 'openroad/autofix/evil.cc'},
      {filename: 'openroad/OpenRoad.cc'},
    ],
    existingLabels: ['size/S', 'drt'],
    baseSha,
    treeEntries: [
      {path: 'drt', type: 'tree'},
      {path: 'psm', type: 'tree'},
      {path: 'sta', type: 'commit'},
      {path: 'OpenRoad.cc', type: 'blob'},
    ],
    recorded,
  });
  const context = {
    repo: {owner: 'The-OpenROAD-Project', repo: 'OpenROAD'},
    payload: {pull_request: {number: 13112}},
  };
  const core = {
    info: () => {},
    warning: (msg) => assert.fail(`unexpected warning: ${msg}`),
  };

  const result = await runLabeler({github, context, core});
  assert.deepEqual(result, ['psm']);
  assert.deepEqual(recorded.pullsGet, {
    owner: 'The-OpenROAD-Project',
    repo: 'OpenROAD',
    pull_number: 13112,
  });
  assert.deepEqual(recorded.listFiles, {
    owner: 'The-OpenROAD-Project',
    repo: 'OpenROAD',
    pull_number: 13112,
    per_page: 100,
  });
  assert.deepEqual(recorded.getTree, {
    owner: 'The-OpenROAD-Project',
    repo: 'OpenROAD',
    tree_sha: `${baseSha}:openroad`,
  });
  assert.deepEqual(recorded.added, [
    {
      owner: 'The-OpenROAD-Project',
      repo: 'OpenROAD',
      issue_number: 13112,
      labels: ['psm'],
    },
  ]);
});

test('workflow entrypoint skips addLabels when already labeled, cap triggers, file list is truncated, or payload lacks PR', async () => {
  const context = {
    repo: {owner: 'The-OpenROAD-Project', repo: 'OpenROAD'},
    payload: {pull_request: {number: 42}},
  };
  const warnings = [];
  const core = {info: () => {}, warning: (msg) => warnings.push(msg)};

  const recAlready = {};
  assert.deepEqual(
    await runLabeler({
      github: makeMockGithub({
        files: [{filename: 'openroad/drt/a.cc'}],
        existingLabels: ['DRT'],
        recorded: recAlready,
      }),
      context,
      core,
    }),
    [],
  );
  assert.equal(recAlready.added, undefined);

  const recCap = {};
  assert.deepEqual(
    await runLabeler({
      github: makeMockGithub({
        files: ['ant', 'cgt', 'cts', 'drt', 'gpl', 'exa'].map((m) => ({
          filename: `openroad/${m}/a.cc`,
        })),
        recorded: recCap,
      }),
      context,
      core,
    }),
    [],
  );
  assert.equal(recCap.added, undefined);

  // Over GitHub's 3,000-file cap skips before paginating listFiles.
  const recOver3000 = {};
  assert.deepEqual(
    await runLabeler({
      github: makeMockGithub({
        files: [{filename: 'openroad/drt/a.cc'}],
        changedFiles: kGitHubMaxPullFiles + 1,
        recorded: recOver3000,
      }),
      context,
      core,
    }),
    [],
  );
  assert.equal(recOver3000.listFiles, undefined);
  assert.equal(recOver3000.added, undefined);

  // Truncated response (fewer files returned than changed_files) also skips.
  const recTruncated = {};
  assert.deepEqual(
    await runLabeler({
      github: makeMockGithub({
        files: [{filename: 'openroad/drt/a.cc'}],
        changedFiles: 10,
        recorded: recTruncated,
      }),
      context,
      core,
    }),
    [],
  );
  assert.equal(recTruncated.added, undefined);

  // Missing openroad/ tree on an older base branch (404) skips cleanly.
  const rec404 = {};
  const gh404 = makeMockGithub({
    files: [{filename: 'src/drt/a.cc'}],
    recorded: rec404,
  });
  gh404.rest.git.getTree = async () => {
    const err = new Error('Not Found');
    err.status = 404;
    throw err;
  };
  assert.deepEqual(await runLabeler({github: gh404, context, core}), []);
  assert.equal(rec404.added, undefined);

  // Missing pull_request in payload warns and returns without API calls.
  const recNoPr = {};
  assert.deepEqual(
    await runLabeler({
      github: makeMockGithub({recorded: recNoPr}),
      context: {repo: context.repo, payload: {}},
      core,
    }),
    [],
  );
  assert.equal(recNoPr.pullsGet, undefined);
  assert.equal(warnings.length, 1);
});
