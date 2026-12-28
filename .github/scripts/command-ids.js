// Command ID reservations, see "Command IDs" in CONTRIBUTING.md.
//
// docs/command_ids.json is the source of truth, docs/command_ids.md is rendered from it.
// Each reservation has the shape:
//   { ids: number[], author, issue: number, purpose, description, reserved: "YYYY-MM-DD", expires: "YYYY-MM-DD" | null }
// where `expires: null` means permanent.

const HEADER_PATH = "firmware/application/src/data_cmd.h";
const JSON_PATH = "docs/command_ids.json";
const MARKDOWN_PATH = "docs/command_ids.md";

const COMMENT_MARKER = "<!-- chameleon-ultra-command-ids -->";
const APPROVED_LABEL = "command id: approved";
const PERMANENT_LABEL = "command id: permanent";
const LABELS = [
  { name: APPROVED_LABEL, color: "0e8a16", description: "Maintainers: approve a request for more than 5 command IDs" },
  { name: PERMANENT_LABEL, color: "5319e7", description: "Maintainers: this command ID reservation never expires" },
];

const MAX_UNAPPROVED_IDS = 5;
const RESERVATION_DAYS = 30;
const MIN_ID = 1000;
const MAX_ID = 0xffff; // The protocol sends the command as a uint16_t

const isoDate = (daysFromNow = 0) =>
  new Date(Date.now() + daysFromNow * 24 * 60 * 60 * 1000).toISOString().slice(0, 10);

const idList = (ids) => ids.map((id) => `\`${id}\``).join(", ");

// Maps ID -> name for every DATA_CMD_* define in C source.
function parseDefines(source) {
  const defines = source.matchAll(/^[ \t]*#[ \t]*define[ \t]+(DATA_CMD_\w+)[ \t]+\(?(\d+)\)?/gm);
  return new Map(Array.from(defines, ([, name, id]) => [Number(id), name]));
}

// Reads the body GitHub generates from the issue form. Returns { problem } if the author has to fix something.
function parseRequest(body) {
  const fields = body
    .replaceAll("\r\n", "\n")
    .match(/^### Command IDs\n([\s\S]*?)\n### Purpose\n([\s\S]*?)\n### Description\n([\s\S]*)$/m);
  if (!fields) return { problem: "I could not read this request. Please keep the headings of the issue form intact." };

  const [idField, purpose, description] = fields.slice(1).map((field) => field.trim());
  if (purpose.length > 100 || description.length > 1000) {
    return { problem: "Please shorten the purpose to 100 and the description to 1000 characters." };
  }

  const ids = new Set();
  for (const token of idField.replace(/\s*-\s*/g, "-").split(/[\s,]+/).filter(Boolean)) {
    const [, first, last = first] = token.match(/^(\d+)(?:-(\d+))?$/) ?? [];
    const [from, to] = [Number(first), Number(last)];
    if (!(MIN_ID <= from && from <= to && to <= MAX_ID)) {
      return {
        problem: `The command IDs must be decimal numbers or ranges between ${MIN_ID} and ${MAX_ID}, for example \`3040, 3042-3044\`.`,
      };
    }
    for (let id = from; id <= to; id++) ids.add(id);
  }
  if (!ids.size) return { problem: "Please list at least one command ID." };

  return { ids: [...ids].sort((a, b) => a - b), purpose, description };
}

function renderMarkdown(reservations, repoUrl) {
  // Issue authors control this text, so neutralize Markdown, HTML and table syntax. Plain links stay clickable.
  const escape = (text) =>
    text
      .replace(/https?:\/\/[\w./?=&%#~+:@-]+|[\\`*_{}[\]<>|#~&!]/g, (match) =>
        match.startsWith("http") ? match : `\\${match}`,
      )
      .replace(/\s*\n\s*/g, "<br>");
  const rows = reservations.map(
    ({ ids, purpose, description, author, issue, reserved, expires }) =>
      `| ${ids.join(", ")} | ${escape(purpose)} | ${escape(description)} | [${escape(author)}](https://github.com/${author}) | [#${issue}](${repoUrl}/issues/${issue}) | ${reserved} | ${expires ?? "never"} |`,
  );

  return [
    "# Reserved command IDs",
    "",
    "<!-- Generated from command_ids.json by .github/scripts/command-ids.js, do not edit. -->",
    "",
    `Command IDs claimed for upcoming PRs and forks. IDs already in use are listed in [data_cmd.h](../${HEADER_PATH}).`,
    `To claim one, [open a reservation issue](${repoUrl}/issues/new?template=command_id.yml).`,
    "",
    "| IDs | Purpose | Description | Author | Issue | Reserved | Expires |",
    "| --- | --- | --- | --- | --- | --- | --- |",
    ...rows,
    "",
  ].join("\n");
}

module.exports = async ({ github, context }) => {
  const { owner, repo } = context.repo;
  const repoUrl = `https://github.com/${owner}/${repo}`;

  // Reads the firmware's IDs and the reservations from one commit of the default branch.
  async function loadState() {
    const { repository } = await github.graphql(
      `query ($owner: String!, $repo: String!, $header: String!, $json: String!) {
        repository(owner: $owner, name: $repo) {
          defaultBranchRef {
            name
            target {
              oid
              ... on Commit {
                header: file(path: $header) { object { ... on Blob { text } } }
                json: file(path: $json) { object { ... on Blob { text } } }
              }
            }
          }
        }
      }`,
      { owner, repo, header: HEADER_PATH, json: JSON_PATH },
    );
    const { name: branch, target } = repository.defaultBranchRef;
    return {
      branch,
      oid: target.oid,
      firmware: parseDefines(target.header.object.text),
      reservations: JSON.parse(target.json.object.text),
    };
  }

  // Commits what `change(state)` returns as { headline, reservations }, or nothing if it returns undefined.
  // `change` runs again on fresh state if someone else pushed in the meantime.
  async function updateReservations(change) {
    for (;;) {
      const state = await loadState();
      const update = await change(state);
      if (!update) return;

      const reservations = update.reservations
        .filter(({ ids }) => ids.length)
        .sort((a, b) => a.ids[0] - b.ids[0]);
      const file = (path, text) => ({ path, contents: Buffer.from(text).toString("base64") });

      try {
        await github.graphql(
          `mutation ($input: CreateCommitOnBranchInput!) {
            createCommitOnBranch(input: $input) { commit { oid } }
          }`,
          {
            input: {
              branch: { repositoryNameWithOwner: `${owner}/${repo}`, branchName: state.branch },
              expectedHeadOid: state.oid,
              message: { headline: update.headline },
              fileChanges: {
                additions: [
                  file(JSON_PATH, `${JSON.stringify(reservations, null, 2)}\n`),
                  file(MARKDOWN_PATH, renderMarkdown(reservations, repoUrl)),
                ],
              },
            },
          },
        );
        return;
      } catch (error) {
        if ((await loadState()).oid === state.oid) throw error;
      }
    }
  }

  // Command IDs a PR adds compared to its merge base, as a map of ID -> name. Renaming a command does not count.
  async function introducedCommands(pullNumber) {
    const files = await github.paginate(github.rest.pulls.listFiles, {
      owner,
      repo,
      pull_number: pullNumber,
      per_page: 100,
    });
    const lines = files.find((file) => file.filename === HEADER_PATH)?.patch?.split("\n") ?? [];
    const definesIn = (sign) =>
      parseDefines(lines.filter((line) => line.startsWith(sign)).map((line) => line.slice(1)).join("\n"));

    const removed = definesIn("-");
    return new Map([...definesIn("+")].filter(([id]) => !removed.has(id)));
  }

  // All open PRs with the command IDs they add. Takes one request per PR, so only call this when needed.
  async function openPulls() {
    const pulls = await github.paginate(github.rest.pulls.list, {
      owner,
      repo,
      state: "open",
      per_page: 100,
    });
    const result = [];
    for (const { number, user } of pulls) {
      result.push({ author: user?.login, commands: await introducedCommands(number) });
    }
    return result;
  }

  const hasOpenPull = (pulls, author, id) =>
    pulls.some((pull) => pull.author === author && pull.commands.has(id));

  // Returns a function that gives the next free ID at or after the given one, never the same one twice.
  async function idSuggester({ firmware, reservations }, requestedIds) {
    const taken = new Set([
      ...requestedIds,
      ...firmware.keys(),
      ...reservations.flatMap(({ ids }) => ids),
      ...(await openPulls()).flatMap(({ commands }) => [...commands.keys()]),
    ]);
    return (id) => {
      while (taken.has(id)) id++;
      taken.add(id);
      return id;
    };
  }

  // Keeps one bot comment per issue or PR up to date. With `onlyUpdate`, stays silent if there is none yet.
  async function comment(number, text, { onlyUpdate = false } = {}) {
    const body = `${COMMENT_MARKER}\n${text}`;
    const comments = await github.paginate(github.rest.issues.listComments, {
      owner,
      repo,
      issue_number: number,
      per_page: 100,
    });
    const existing = comments.find(
      ({ user, body }) => user?.login === "github-actions[bot]" && body?.startsWith(COMMENT_MARKER),
    );

    if (existing) {
      if (existing.body !== body) {
        await github.rest.issues.updateComment({ owner, repo, comment_id: existing.id, body });
      }
    } else if (!onlyUpdate) {
      await github.rest.issues.createComment({ owner, repo, issue_number: number, body });
    }
  }

  async function ensureLabels() {
    for (const label of LABELS) {
      try {
        await github.rest.issues.createLabel({ owner, repo, ...label });
      } catch (error) {
        if (error.status !== 422) throw error; // 422: the label already exists
      }
    }
  }

  async function claim(issue, approved) {
    const reject = async (text) => {
      await comment(issue.number, text);
      // An approval covers only the request the maintainer saw, not later edits.
      if (approved) {
        await github.rest.issues.removeLabel({ owner, repo, issue_number: issue.number, name: APPROVED_LABEL });
      }
    };

    const request = parseRequest(issue.body);
    let reservation;
    let conflicts;

    await updateReservations(async (state) => {
      conflicts = [];
      reservation = state.reservations.find((entry) => entry.issue === issue.number);
      if (reservation || request.problem) return;

      const holders = new Map(state.reservations.flatMap((entry) => entry.ids.map((id) => [id, entry])));
      const taken = request.ids.filter((id) => state.firmware.has(id) || holders.has(id));
      if (taken.length) {
        const suggest = await idSuggester(state, request.ids);
        conflicts = taken.map((id) => {
          const holder = state.firmware.has(id)
            ? `already used by \`${state.firmware.get(id)}\``
            : `reserved by ${holders.get(id).author} in #${holders.get(id).issue}`;
          return `- \`${id}\` is ${holder}. The next free ID is \`${suggest(id)}\`.`;
        });
        return;
      }
      if (request.ids.length > MAX_UNAPPROVED_IDS && !approved) return;

      // Read the labels again, the event only knows those from when it was triggered.
      const { data: current } = await github.rest.issues.get({ owner, repo, issue_number: issue.number });
      const permanent = current.labels.some(({ name }) => name === PERMANENT_LABEL);
      reservation = {
        ids: request.ids,
        author: issue.user.login,
        issue: issue.number,
        purpose: request.purpose,
        description: request.description,
        reserved: isoDate(),
        expires: permanent ? null : isoDate(RESERVATION_DAYS),
      };
      return {
        headline: `chore: reserve command IDs for ${reservation.author} (#${issue.number})`,
        reservations: [...state.reservations, reservation],
      };
    });

    if (reservation) {
      await comment(issue.number, reservedText(reservation));
      await github.rest.issues.update({
        owner,
        repo,
        issue_number: issue.number,
        state: "closed",
        state_reason: "completed",
      });
    } else if (request.problem) {
      await reject(`${request.problem} Edit the issue and I will try again.`);
    } else if (conflicts.length) {
      await reject(
        [
          "Thanks for checking in first! Sadly not all of these command IDs are available:",
          "",
          ...conflicts,
          "",
          "Edit the issue to pick other IDs and I will try again.",
        ].join("\n"),
      );
    } else {
      await reject(
        `Requests for more than ${MAX_UNAPPROVED_IDS} command IDs need approval. A maintainer can approve this one by adding the \`${APPROVED_LABEL}\` label.`,
      );
    }
  }

  function reservedText({ ids, author, expires }) {
    const duration = expires
      ? `The reservation expires on ${expires} unless you have an open PR that uses it by then.`
      : "The reservation is permanent.";
    return `Reserved ${idList(ids)} for @${author}. ${duration}\n\nSee [all reservations](${repoUrl}/blob/HEAD/${MARKDOWN_PATH}). Editing this issue does not change the reservation.`;
  }

  // Makes the reservation match whether the issue currently has the permanent label.
  async function syncPermanent(issue) {
    const permanent = issue.labels.some(({ name }) => name === PERMANENT_LABEL);
    let changed;
    await updateReservations(({ reservations }) => {
      changed = undefined;
      const reservation = reservations.find((entry) => entry.issue === issue.number);
      if (!reservation || (reservation.expires === null) === permanent) return;

      changed = { ...reservation, expires: permanent ? null : isoDate(RESERVATION_DAYS) };
      return {
        headline: `chore: make command ID reservation ${permanent ? "permanent" : "temporary"} (#${issue.number})`,
        reservations: reservations.map((entry) => (entry === reservation ? changed : entry)),
      };
    });
    if (changed) await comment(issue.number, reservedText(changed));
  }

  async function handleIssue({ action, issue, label }) {
    await ensureLabels();
    const isLabelEvent = action === "labeled" || action === "unlabeled";
    if (isLabelEvent && label.name === PERMANENT_LABEL) return syncPermanent(issue);

    // GitHub lets only people with triage access or higher add labels, so the label itself proves the approval.
    const approved = action === "labeled" && label.name === APPROVED_LABEL;
    if (issue.state === "open" && (approved || !isLabelEvent)) await claim(issue, approved);
  }

  async function checkPull(pull) {
    const author = pull.user.login;
    const commands = await introducedCommands(pull.number);
    const state = commands.size ? await loadState() : { firmware: new Map(), reservations: [] };

    const conflicts = [];
    const own = [];
    for (const [id, name] of commands) {
      const usedBy = state.firmware.get(id);
      const reservation = state.reservations.find(({ ids }) => ids.includes(id));
      if (usedBy && usedBy !== name) {
        conflicts.push({ id, name, reason: `already used by \`${usedBy}\`` });
      } else if (reservation && reservation.author !== author) {
        conflicts.push({ id, name, reason: `reserved by ${reservation.author} in #${reservation.issue}` });
      } else if (reservation) {
        own.push(`- \`${id}\` (\`${name}\`) is reserved by you in #${reservation.issue}.`);
      }
    }

    const sections = [];
    if (conflicts.length) {
      const suggest = await idSuggester(state, commands.keys());
      sections.push(
        `Hi @${author}, thanks for the PR! Some of its new command IDs are already claimed. Could you please switch to other ones?`,
        conflicts
          .map(({ id, name, reason }) => `- \`${id}\` (\`${name}\`) is ${reason}. The next free ID is \`${suggest(id)}\`.`)
          .join("\n"),
        `You can [reserve the new IDs](${repoUrl}/issues/new?template=command_id.yml) so nobody else takes them in the meantime.`,
      );
    }
    if (own.length) {
      sections.push(
        "This PR uses reserved command IDs:",
        own.join("\n"),
        "They are kept while the PR is open and released once it is merged or closed.",
      );
    }

    if (sections.length) {
      await comment(pull.number, sections.join("\n\n"));
    } else {
      await comment(pull.number, "This PR has no command ID conflicts.", { onlyUpdate: true });
    }
  }

  // Drops the author's reservations for the IDs in a merged or closed PR.
  // Without a merge, permanent reservations and IDs in another open PR of the author stay.
  async function releasePull(pull) {
    const author = pull.user.login;
    const commands = await introducedCommands(pull.number);
    if (!commands.size) return;

    let released;
    await updateReservations(async ({ reservations }) => {
      released = [];
      const candidates = reservations.filter(
        (entry) =>
          entry.author === author &&
          (pull.merged || entry.expires !== null) &&
          entry.ids.some((id) => commands.has(id)),
      );
      if (!candidates.length) return;

      const pulls = pull.merged ? [] : await openPulls();
      const isReleased = (id) => commands.has(id) && !hasOpenPull(pulls, author, id);
      released = candidates.flatMap(({ ids }) => ids.filter(isReleased));
      if (!released.length) return;

      return {
        headline: `chore: release command IDs of ${author} (#${pull.number})`,
        reservations: reservations.map((entry) =>
          candidates.includes(entry)
            ? {
                ...entry,
                ids: entry.ids.filter((id) => !isReleased(id)),
                // The month without a PR starts now for whatever is left.
                expires: entry.expires && isoDate(RESERVATION_DAYS),
              }
            : entry,
        ),
      };
    });

    if (released.length) {
      await comment(
        pull.number,
        `This PR was ${pull.merged ? "merged" : "closed"}, so I released the reservation of ${idList(released)}.`,
      );
    }
  }

  // Removes reservations past their date, or extends them if the author has an open PR using any of the IDs.
  async function expireReservations() {
    let expired;
    await updateReservations(async ({ reservations }) => {
      expired = [];
      const due = reservations.filter(({ expires }) => expires && expires <= isoDate());
      if (!due.length) return;

      const pulls = await openPulls();
      expired = due.filter(({ ids, author }) => !ids.some((id) => hasOpenPull(pulls, author, id)));
      return {
        headline: "chore: expire or extend command ID reservations",
        reservations: reservations
          .filter((entry) => !expired.includes(entry))
          .map((entry) => (due.includes(entry) ? { ...entry, expires: isoDate(RESERVATION_DAYS) } : entry)),
      };
    });

    for (const { issue, ids, author } of expired) {
      await github.rest.issues.createComment({
        owner,
        repo,
        issue_number: issue,
        body: `@${author}, the reservation of ${idList(ids)} expired because no open PR uses it. If you still need it, please [open a new one](${repoUrl}/issues/new?template=command_id.yml).`,
      });
    }
  }

  switch (context.eventName) {
    case "issues":
      return handleIssue(context.payload);
    case "pull_request_target":
      return context.payload.action === "closed"
        ? releasePull(context.payload.pull_request)
        : checkPull(context.payload.pull_request);
    case "schedule":
      return expireReservations();
  }
};

module.exports.renderMarkdown = renderMarkdown;
