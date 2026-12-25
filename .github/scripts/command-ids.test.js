// Run with: node --test .github/scripts/command-ids.test.js
const { test } = require("node:test");
const assert = require("node:assert/strict");
const run = require("./command-ids.js");

const APPROVED = { name: "command id: approved" };
const PERMANENT = { name: "command id: permanent" };
const daysFromNow = (days) => new Date(Date.now() + days * 86400000).toISOString().slice(0, 10);

const reservation = (fields) => ({
  ids: [3040],
  author: "alice",
  issue: 1,
  purpose: "purpose",
  description: "description",
  reserved: daysFromNow(0),
  expires: daysFromNow(30),
  ...fields,
});

const issue = (ids, fields) => ({
  number: 1,
  state: "open",
  user: { login: "alice" },
  labels: [],
  body: `### Command IDs\n\n${ids}\n\n### Purpose\n\nTest\n\n### Description\n\nSome | text`,
  ...fields,
});

const defines = (commands) =>
  Object.entries(commands).map(([id, name]) => `#define DATA_CMD_${name}    (${id})`);

// An in-memory repository. `pulls` maps PR numbers to { author, adds, removes }.
function fakeRepo({ reservations = [], pulls = {}, currentIssue, beforeCommit } = {}) {
  const repo = { reservations, head: 0, commits: [], comments: [], closed: [], removedLabels: [] };
  const listFiles = async ({ pull_number }) => {
    const { adds = {}, removes = {} } = pulls[pull_number];
    const patch = [...defines(removes).map((l) => `-${l}`), ...defines(adds).map((l) => `+${l}`)].join("\n");
    return [{ filename: "firmware/application/src/data_cmd.h", patch }];
  };
  const github = {
    paginate: (method, args) => method(args),
    graphql: async (query, { input }) => {
      if (!input) {
        const header = { object: { text: defines({ 3000: "EM410X_SCAN", 3001: "EM410X_WRITE" }).join("\n") } };
        const json = { object: { text: JSON.stringify(repo.reservations) } };
        return { repository: { defaultBranchRef: { name: "main", target: { oid: repo.head, header, json } } } };
      }
      beforeCommit?.(repo);
      if (input.expectedHeadOid !== repo.head) throw new Error("stale head");
      const [json, markdown] = input.fileChanges.additions.map((f) => Buffer.from(f.contents, "base64").toString());
      repo.reservations = JSON.parse(json);
      repo.head++;
      repo.commits.push({ headline: input.message.headline, markdown });
    },
    rest: {
      pulls: {
        listFiles,
        list: async () =>
          Object.entries(pulls)
            .filter(([, pull]) => !pull.closed)
            .map(([number, { author }]) => ({ number: Number(number), user: { login: author } })),
      },
      issues: {
        get: async () => ({ data: currentIssue }),
        update: async ({ issue_number }) => repo.closed.push(issue_number),
        createLabel: async () => {
          throw Object.assign(new Error("exists"), { status: 422 });
        },
        removeLabel: async ({ name }) => repo.removedLabels.push(name),
        listComments: async ({ issue_number }) => repo.comments.filter((c) => c.issue_number === issue_number),
        createComment: async ({ issue_number, body }) =>
          repo.comments.push({ id: repo.comments.length, issue_number, body, user: { login: "github-actions[bot]" } }),
        updateComment: async ({ comment_id, body }) => {
          repo.comments[comment_id].body = body;
        },
      },
    },
  };
  repo.send = (eventName, payload) =>
    run({ github, context: { repo: { owner: "o", repo: "r" }, eventName, payload } });
  return repo;
}

const pullEvent = (action, number, author, merged = false) => ({
  action,
  pull_request: { number, merged, user: { login: author } },
});

test("claims IDs and ranges, then closes the issue", async () => {
  const request = issue("3042-3043, 3040");
  const repo = fakeRepo({ currentIssue: request });
  await repo.send("issues", { action: "opened", issue: request });

  assert.deepEqual(repo.reservations, [
    reservation({ ids: [3040, 3042, 3043], purpose: "Test", description: "Some | text" }),
  ]);
  assert.match(repo.commits[0].markdown, /\| 3040, 3042, 3043 \| Test \| Some \\\| text \|/);
  assert.deepEqual(repo.closed, [1]);
});

test("rejects taken and malformed IDs without a commit", async () => {
  const pulls = { 9: { author: "carol", adds: { 3002: "OTHER" } } };
  const repo = fakeRepo({ reservations: [reservation({ ids: [3003], author: "bob", issue: 7 })], pulls });
  await repo.send("issues", { action: "opened", issue: issue("3000, 3003") });
  assert.match(repo.comments[0].body, /`3000` is already used by `DATA_CMD_EM410X_SCAN`.*`3004`/);
  assert.match(repo.comments[0].body, /`3003` is reserved by bob in #7.*`3005`/);

  for (const ids of ["abc", "12", "3044-3040", "70000", "1000-99999999999", "_No response_"]) {
    await repo.send("issues", { action: "edited", issue: issue(ids) });
    assert.match(repo.comments[0].body, /must be decimal numbers/, ids);
  }
  assert.equal(repo.commits.length, 0);
  assert.equal(repo.comments.length, 1);
  assert.deepEqual(repo.closed, []);
});

test("more than 5 IDs need the approval label", async () => {
  const request = issue("3040-3045", { labels: [APPROVED, PERMANENT] });
  const repo = fakeRepo({ currentIssue: request });
  // A leftover label does not approve a later edit, only adding it does.
  await repo.send("issues", { action: "edited", issue: request });
  assert.equal(repo.commits.length, 0);
  assert.match(repo.comments[0].body, /need approval/);

  await repo.send("issues", { action: "labeled", label: APPROVED, issue: request });
  assert.equal(repo.reservations[0].ids.length, 6);
  assert.equal(repo.reservations[0].expires, null);
});

test("a failed approval has to be given again", async () => {
  const repo = fakeRepo();
  await repo.send("issues", { action: "labeled", label: APPROVED, issue: issue("3000-3005") });
  assert.deepEqual(repo.removedLabels, [APPROVED.name]);
  assert.equal(repo.commits.length, 0);
});

test("retries on a concurrent push and sees what it changed", async () => {
  const request = issue("3040");
  let raced = false;
  const repo = fakeRepo({
    currentIssue: request,
    beforeCommit: (state) => {
      if (raced) return;
      raced = true;
      state.reservations = [reservation({ author: "bob", issue: 2 })];
      state.head++;
    },
  });
  await repo.send("issues", { action: "opened", issue: request });
  assert.equal(repo.reservations.length, 1);
  assert.match(repo.comments[0].body, /`3040` is reserved by bob in #2/);
});

test("the permanent label toggles expiry", async () => {
  const repo = fakeRepo({ reservations: [reservation()] });
  const closed = { state: "closed" };
  await repo.send("issues", { action: "labeled", label: PERMANENT, issue: issue("", { ...closed, labels: [PERMANENT] }) });
  assert.equal(repo.reservations[0].expires, null);
  await repo.send("issues", { action: "unlabeled", label: PERMANENT, issue: issue("", closed) });
  assert.equal(repo.reservations[0].expires, daysFromNow(30));
});

test("PR check reports conflicts and links own reservations", async () => {
  const pulls = {
    5: { author: "bob", adds: { 3000: "NEW", 3001: "RENAMED", 3040: "A", 3041: "B", 3050: "C" }, removes: { 3001: "OLD" } },
  };
  const repo = fakeRepo({
    reservations: [reservation(), reservation({ ids: [3041], author: "bob", issue: 2 })],
    pulls,
  });
  await repo.send("pull_request_target", pullEvent("opened", 5, "bob"));
  const { body } = repo.comments[0];
  assert.match(body, /`3000` \(`DATA_CMD_NEW`\) is already used by `DATA_CMD_EM410X_SCAN`/);
  assert.match(body, /`3040` \(`DATA_CMD_A`\) is reserved by alice in #1\. The next free ID is `3042`/);
  assert.match(body, /`3041` \(`DATA_CMD_B`\) is reserved by you in #2/);
  assert.doesNotMatch(body, /RENAMED|3050/);

  pulls[5].adds = { 3050: "C" };
  await repo.send("pull_request_target", pullEvent("synchronize", 5, "bob"));
  assert.equal(repo.comments.length, 1);
  assert.match(repo.comments[0].body, /no command ID conflicts/);
});

test("closing a PR releases only the author's IDs it used", async () => {
  const pulls = { 5: { author: "alice", closed: true, adds: { 3040: "A", 3050: "B", 3060: "C", 3070: "D" } } };
  const reservations = [
    reservation({ ids: [3040, 3041], expires: daysFromNow(2) }),
    reservation({ ids: [3050], author: "bob", issue: 2 }),
    reservation({ ids: [3060], issue: 3, expires: null }),
    reservation({ ids: [3070], issue: 4 }),
  ];
  const idsLeft = (repo) => repo.reservations.map(({ ids }) => ids);

  const unmerged = fakeRepo({ reservations, pulls: { ...pulls, 6: { author: "alice", adds: { 3070: "D" } } } });
  await unmerged.send("pull_request_target", pullEvent("closed", 5, "alice"));
  assert.deepEqual(idsLeft(unmerged), [[3041], [3050], [3060], [3070]]);
  assert.equal(unmerged.reservations[0].expires, daysFromNow(30));

  const merged = fakeRepo({ reservations, pulls });
  await merged.send("pull_request_target", pullEvent("closed", 5, "alice", true));
  assert.deepEqual(idsLeft(merged), [[3041], [3050]]);
});

test("the daily run expires reservations without an open PR", async () => {
  const past = daysFromNow(-1);
  const repo = fakeRepo({
    reservations: [
      reservation({ expires: past }),
      reservation({ ids: [3050], author: "bob", issue: 2, expires: past }),
      reservation({ ids: [3060], issue: 3, expires: null }),
      reservation({ ids: [3070], issue: 4 }),
    ],
    // Someone else's PR does not keep alice's reservation alive.
    pulls: { 5: { author: "bob", adds: { 3040: "A", 3050: "B" } } },
  });
  await repo.send("schedule", {});
  assert.deepEqual(repo.reservations.map(({ issue }) => issue), [2, 3, 4]);
  assert.equal(repo.reservations[0].expires, daysFromNow(30));
  assert.deepEqual(repo.comments.map((c) => c.issue_number), [1]);
});
