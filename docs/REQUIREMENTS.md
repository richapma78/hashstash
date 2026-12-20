# Requirements: building from what was asked

A project in hashstash can keep **what it was asked to do** next to the code, as
entries the code is built from. A person asks for something in a chat; the agent
they talk to records the prompt and breaks it down into requirements. Each
requirement is then handed out to agents that ask for work, as **three pieces**:
one agent builds it, the tests that prove it are written (by that agent or another),
and an agent that did neither runs those tests and judges the result. Only when that
evaluation passes is the requirement implemented. Every commit is recorded under the
requirement it was made for. At any moment the project can say what was asked, what
is being worked on and by whom, what is implemented, when, by whom it was built,
tested and evaluated, and in which commit.

This document is the reference: what a requirement holds, how one is recorded,
served, kept open and finished, how a project can refuse changes that belong to no
requirement, and how to run agents on it unattended.

* [What a requirement holds](#what-a-requirement-holds)
* [Its life: three pieces of work](#its-life-three-pieces-of-work)
* [Recording: from a prompt to requirements](#recording-from-a-prompt-to-requirements)
* [Asking for work](#asking-for-work)
* [Keeping it open](#keeping-it-open)
* [The scratch pad](#the-scratch-pad)
* [Building](#building)
* [Writing the tests](#writing-the-tests)
* [Evaluating](#evaluating)
* [When an agent cannot go on](#when-an-agent-cannot-go-on)
* [Changes only for a requirement](#changes-only-for-a-requirement)
* [Settings](#settings)
* [With a hub](#with-a-hub)
* [Running agents unattended](#running-agents-unattended)
* [Commands and tools](#commands-and-tools)
* [What it does not do](#what-it-does-not-do)

## What a requirement holds

| Field | What it is |
|---|---|
| `id` | `REQ-<n>`, or an id of your own (a ticket number) |
| prompt | The request it came from, word for word, with who asked, where, and which agent recorded it (`P-<n>`). One prompt usually gives several requirements |
| `title` | What it is, in a few words |
| `statement` | What must be true when it is met, and why it is wanted |
| `checks` | How to tell it is met: one or more things that can be tested. Each check gets **tests** (test definitions in the store that prove it), and in the end the evaluator's verdict: passed or failed, with what was seen, by whom and when |
| `brief` | The work order for the agent that takes it: where the code is, what exists already, what to add or change, what must not change, how to test it |
| `difficulty` | 1 to 5, with `difficulty_why` saying what makes it that hard |
| `kind`, `priority` | `feature`, `bug` or `chore`; higher priority is served first (default: bug 2, feature 1, chore 0) |
| `depends` | Requirements that must be implemented and on the shared branch before this one is served |
| `scope` | Files and definitions it is expected to touch (for the reader; not enforced) |
| state | `open` (and which piece of work is next), `claimed` (by whom, for which piece, until when), `implemented` (when, built by, tests by, evaluated by, in which commit), `blocked` (with its question), `dropped` |
| pieces of work | Who built it and when, who wrote its tests and when, who evaluated it, how many evaluations it went through, and the evaluator's run of its tests |
| scratch pad | Notes kept with it, in order, by everyone who worked on it |
| changes | The commits made for it: commit, agent, time, summary, the definitions changed, and whether it is on the shared branch |

The difficulty scale:

| | |
|---|---|
| 1 | One definition, mechanical, nothing to decide |
| 2 | A few definitions in one file, the approach is clear |
| 3 | Several files or a small new module, some design inside stated limits |
| 4 | Cuts across the project, changes an interface or stored data, needs careful tests |
| 5 | Architecture or an open question; give it to the most capable agent and have a person review it |

The brief and the difficulty are there for one reason: the agent that takes a
requirement has usually never seen the conversation it came from. What is written
in the requirement is all it has. The difficulty tells whoever hands out the work
which agent to give it to, and tells the agent what it is walking into.

## Its life: three pieces of work

A requirement is not implemented because the agent that built it says so. It goes
through three pieces of work, and each is handed out on its own to an agent that asks:

| Piece | What is done | Finished when |
|---|---|---|
| **build** | The code is written and committed | A commit was made for it (or nothing had to change, with the reason) |
| **tests** | Test definitions that prove each check are written and named for the check | Every check names tests that are committed in the store |
| **evaluate** | The tests are run and every check is judged, by an agent that neither built it nor wrote its tests | Every check passed: the requirement is **implemented**. Otherwise it is **sent back** |

```
              build                tests              evaluate (another agent)
   open ───▶ claimed ───▶ open ───▶ claimed ───▶ open ───▶ claimed ───▶ implemented
    ▲                                                          │
    └──────────── sent back, with the findings on the pad ◀────┘
   at any point: released or lapsed (open again), blocked (a question for a person), dropped
```

* The same agent may build and write the tests, or two agents may: the builder names
  the tests while it builds and that piece is done with the build; if it names none,
  the tests are the next piece of work for whoever asks. An agent that takes only
  test work (`--work tests`) can write the tests before there is code.
* **Evaluation is by another agent.** Whoever built the requirement or wrote its
  tests, in this round or an earlier one, is not given it to evaluate.
* **Evaluation is on the shared branch.** A requirement is handed out for evaluation
  only once all its commits have landed (with a hub: the verified push was accepted;
  without one: `hs verify` passed), so it is judged as everyone gets it. An
  implemented requirement has therefore landed, and requirements that depend on it
  are served from that moment.
* **Not passed, it goes back.** The evaluator says what must be done again (the build,
  the tests, or both) and what it found. That is written on the pad, the builder and
  the test writer are told, and the piece is handed out again.

Besides these: **blocked** (nobody can go on until a person answers its question)
and **dropped** (not wanted any more; it stays on record).

## Recording: from a prompt to requirements

When a person asks an agent for a feature, a fix or a change, the agent records it
before building it:

```
hs_requirements_record
  prompt:  the request, word for word
  author:  who asked          source: "chat", a ticket URL, a document
  requirements: [ { title, statement, checks: [{text, tests}], brief,
                    difficulty, difficulty_why, kind, priority, depends, scope } ... ]
```

A check's `tests` are usually left out when recording: writing them is one of the
pieces of work the requirement is handed out as. Name them only when they exist.

From a terminal: `hs req record --requirements <file.json> --prompt "..."`, where the
file holds the same array.

A requirement too thin for another agent to work from is refused, and the refusal
says what is missing. Nothing of the call is stored when any of them is refused.
The rules:

* `title`: at least two words.
* `statement`: at least a sentence (40 characters, 6 words).
* `checks`: at least one, each something that can be tested (20 characters, 4
  words): an input and the output expected, an error for a bad case, a state after a
  command, a test that must pass. Not "works well".
* `brief`: a real work order (120 characters, 20 words).
* `difficulty`: 1 to 5, with `difficulty_why`.
* `depends`: ids that exist, or `#<n>` for the n-th requirement of the same call.
  Dependencies may not go round in a circle.

Split anything one agent cannot finish in one go into several requirements and say
which depend on which. More requirements can be added to a prompt later (`prompt:
"P-3"`). A recorded requirement can be changed (`amend`), and what was changed is
written on its pad; the agent holding it is told.

## Asking for work

```
hs_requirement_claim                          hs req next
hs_requirement_claim  max_difficulty: 3       hs req next --max-difficulty 3
hs_requirement_claim  work: ["evaluate"]      hs req next --work evaluate
hs_requirement_claim  id: "REQ-7"             hs req claim REQ-7
```

Without an id the agent is given **the next piece of work that can be done**:

1. the requirement is open,
2. everything it depends on is implemented and landed,
3. its difficulty is within what the agent asked for,
4. the piece it needs next is a kind of work the agent takes (`work`: `build`,
   `tests`, `evaluate`; all three when not said),
5. for an evaluation: its commits have landed, and the agent neither built it nor
   wrote its tests,
6. among those: the highest priority; then what is nearest to done (an evaluation
   before tests, tests before a new build), so work is finished before more is
   started; then the oldest.

The answer says which piece is the agent's (`work`), what to do (`next`), and
carries the whole work order: the prompt, the statement, the checks and their
tests, the brief, the scratch pad and commits of whoever worked on it before, and
what the last holder left uncommitted in the store. When there is nothing to take the
answer says why: how many are held by others, blocked, outside the difficulty or the
kinds of work asked for, and which are waiting for what. `wait` (`--wait <seconds>`)
holds the call until one can be taken.

An agent holds **one requirement at a time**. Asking again while holding one gives
that one back, so an agent that was restarted and asks for work carries on where it
was.

A claimed requirement becomes the agent's *work item*: its locks, its requests to
other agents and its commits all show which requirement they are for.

## Keeping it open

A claim lasts `claim_minutes` (30 by default) and is renewed by **every sign of
work under it**: a lock taken, a change saved, blocks moved, a commit, a note on the
pad, tests named, a test run, a verdict on a check, or an explicit `keep`
(`hs req keep`) when the agent only reads for a long time.

A claim that nobody kept open **lapses**. The requirement is open again for the same
piece of work, and the next agent that asks is given it with everything the one
before left: the pad, the commits, the tests named so far, the uncommitted changes. Whoever recorded the
requirement is told (`hs inbox`).

This is deliberately different from a lock on code. A lock is never renewed, because
other agents are waiting for that code. A requirement spans many locks and may take
hours; what must not happen is that an agent that crashed, ran out of context or was
stopped holds it for good.

## The scratch pad

Every requirement has a pad: notes in order, each with who wrote it and when.
hashstash writes the trail on it by itself (recorded, claimed and for which piece,
lapsed, released, built, tests named and written, each test run, sent back with the
findings, blocked and answered, amended, implemented). Agents write the rest:

```
hs_requirement_note  text: "..."          hs req note "..."
```

Write what an agent starting with an empty context needs: the plan, what was found
in the code, decisions and why, what is done, what is half done and where, what to
do next. Write as you go, not at the end; a claim can lapse at any moment. The pad
is what makes the work resumable, and it is given to the next agent first thing.

Anyone may write on any requirement's pad (a reviewer's remark, a hint from the
agent that recorded it). A note on the one you hold renews your claim.

## Building

The agent that holds a requirement to build it works the usual cycle: lock, edit,
verify, commit. Every commit made while holding it is recorded as a change made for
it; a commit made earlier can be recorded afterwards (`hs req change <commit>`).

The builder **does not mark the checks**. When the code is committed it finishes its
piece:

```
hs_requirement_update  action: done  summary: "..."        hs req done -m "..."
```

This is refused while the agent has uncommitted changes (what is handed on is what
is committed) or no commit is recorded for the requirement. If it turned out to be
met already, say so: `no_change` with a summary of what was found.

The builder may write the tests too: it adds them, commits, and names them for each
check (see below). If every check names tests when the build is finished, the tests
are done with it and the requirement goes straight to evaluation.

## Writing the tests

For every check, one or more test definitions that pass only if the check is true:
the input the check names, the output it expects, the error for the bad case. They
are written from the checks and the statement, not from what the code happens to do.
The agent adds them to the store like any code, commits, and names them:

```
hs_requirement_update  action: tests  check: 2  tests: ["tests/test_ops.py:test_mul_negative"]
hs req tests 2 tests/test_ops.py:test_mul_negative
```

A name must be a test definition in the store. One test may serve several checks,
and a check may have several tests. When every check has its tests and they are
committed: `hs req done`.

If the code is there and a test fails because the code is wrong, the test stays as
it is; the agent says so on the pad, and the evaluation sends the code back.

## Evaluating

The evaluator did not build the requirement and did not write its tests, and nothing
counts but what it sees itself:

1. **Pull**, so its store has the shared branch.
2. **Run the tests**: `hs req run` (`hs_requirement_update` `run`) runs the tests of
   every check in the evaluator's own store and records what each did with the
   requirement. A result another agent saw does not count.
3. **Judge every check.** Read its tests: do they show what the check says, or would
   they pass anyway?

   ```
   hs req check 1                              passed
   hs req check 2 --fail --evidence "..."      failed, with what was found
   ```

   A check passes only if every one of its tests passed in the evaluator's run. A
   check that fails needs the evidence: which test failed and how, or why its tests
   do not show what the check says.
4. **Finish or send back.** Every check passed: `hs req done`, and the requirement is
   **implemented**, with the date, who built it, who wrote its tests, who evaluated
   it, and the commit. Otherwise:

   ```
   hs req reject --to build -m "mul(4, 3) returns 7 where test_mul expects 12"
   hs req reject --to tests -m "check 2 has no test for the empty list"
   hs req reject --to both  -m "..."
   ```

   The findings and the verdicts go on the pad, the builder and the test writer are
   told (`hs inbox`), and that piece of work is handed out again. When it comes back
   for evaluation, the same evaluator may be given it.

An evaluator changes no code and no test. Where the project builds only from
requirements (`require = "block"`), its locks, saves and commits are refused while
it holds a requirement to evaluate it.

A requirement found wrong later is **reopened** with the reason: it is to be built,
tested and evaluated again, and its history stays.

## When an agent cannot go on

* **Release** it with a handoff note: `hs req release -m "what is done, what is not,
  where to start"`. It is open again for the next agent. Someone running the agents
  can release another agent's claim (`--force`) when that agent is known to be gone.
* **Block** it with the question a person must answer: `hs req block -m "..."`. Nobody
  is given it until `hs req unblock <id> -m "the answer"`. The question goes to whoever
  recorded the requirement; the answer is written on the pad and goes back to the
  agent that asked.
* **Drop** it when it is not wanted any more: `hs req drop <id> -m "why"`.

## Changes only for a requirement

With `require = "block"` the project is built only from requirements:

* a lock, a save, a move of blocks and a commit are refused for an agent that holds
  no requirement open. The refusal says so and how to get one. Nothing is changed.
* a hub refuses a push that brings a commit not recorded under a requirement.

Reading, searching, recording requirements, notes kept beside the code and running
tests need none. `require = "warn"` lets everything through and says on the commit
that it was made for no requirement. `require = "off"` (the default) only records.

## Settings

In `.hs/config.toml` of the store that coordinates the project (the hub's copy when
there is a hub):

```toml
[requirements]
require = "off"       # off | warn | block
claim_minutes = 30    # how long a claim stays open without a sign of work
evaluator = "other"   # other: an agent that neither built it nor wrote its tests | any
```

`evaluator = "any"` lets the agent that built a requirement evaluate it too. It is
meant for a project one agent works on alone; the three pieces of work stay, and
the record still says who did each.

## With a hub

Requirements live where the locks and work items live: on the hub when the project
has one, otherwise in the local store. With a hub, every agent on every machine sees
the same requirements, a claim holds against all of them, and **the hub's settings
are the ones that count**; a clone's own `[requirements]` plays no part.

On a hub with access keys, recording and changing requirements needs a key; reading
them does not. A worker key is issued for one requirement: issue it for the
requirement's id (`hs key issue REQ-7`; no title needed, it is taken from the
requirement) and the agent holding that key works as that requirement and can claim
only that one. When the agent is replaced, a new key for the same id lets the new
agent carry on with the claim, the pad and the locks. Every agent with a key for
REQ-7 acts under the name REQ-7, so for the rule that an evaluator did not build or
test, **the key is what tells them apart**: give the evaluator a key of its own, and
the hub refuses the evaluation to the keys that built it or wrote its tests.

The hub's website lists them under **Requirements** (`/ui/p/<project>/requirements`):
state, holder, difficulty, checks met, the date and the commit, and for each one the
prompt, the brief, the changes made for it and the pad.

A hub from before requirements does not keep them. A client that asks is told so;
locks, saves and commits work as before.

## Running agents unattended

The pieces above are what a loop of agents needs:

1. **Someone records the work.** A person talks to one agent, which records the
   prompt and the requirements. That agent does not have to build anything.
2. **Workers ask for work.** Each worker runs the same loop:

   ```
   hs req next --max-difficulty <what this agent can do> --wait 300 --json
   # exit 3: nothing to take now. Otherwise the answer says which piece is yours:
   #   build     lock, edit, verify, commit; hs req done; hs push
   #   tests     write the tests, commit, hs req tests <n> <test>...; hs req done; hs push
   #   evaluate  hs pull; hs req run; hs req check <n> ...; hs req done, or hs req reject
   # Write the pad as you go. Then ask again.
   ```

   Through MCP the same loop is `hs_requirement_claim` … `hs_requirement_update
   done`, `hs_push`. Workers can specialise: builders with `--work build,tests`,
   evaluators with `--work evaluate`. At least two agents are needed for a
   requirement to get through (one to build and test, another to evaluate), unless
   the project sets `evaluator = "any"`.
3. **A worker that dies is replaced by itself.** Its claim lapses after
   `claim_minutes`; the next worker to ask is given the same requirement with its
   pad, commits and uncommitted changes. A replacement with the same agent name
   (or a worker key for the same requirement) owns those uncommitted changes; one
   with another name is shown them and commits them by naming them
   (`hs commit -m "..." <name>...`).
4. **Order is kept.** A requirement is served only after what it depends on has
   landed, so workers build on code that is on the shared branch and verified.
5. **People are asked when needed.** A worker that needs a decision blocks the
   requirement with its question; the recorder finds it in `hs inbox`, and the
   answer reopens it.
6. **Nothing slips in.** With `require = "block"` no change is made and no push is
   accepted that does not belong to a requirement.
7. **Nothing is implemented on its builder's word.** A second agent runs the tests
   and judges every check, and what does not pass goes round again with the findings.

Use the difficulty to match agents to work: a small, cheap model with
`--max-difficulty 2`, the most capable one with `--min-difficulty 4`.

## Commands and tools

| To | Command | Tool |
|---|---|---|
| Record a prompt and its requirements | `hs req record --requirements f.json --prompt "..."` | `hs_requirements_record` |
| List them | `hs req [list] [--all] [--status s]` | `hs_requirements` |
| See one in full | `hs req show [id]`, `hs req pad [id]` | `hs_requirement` |
| Ask for work | `hs req next [--work build,tests,evaluate] [--max-difficulty N] [--min-difficulty N] [--wait S]` | `hs_requirement_claim` |
| Take a certain one | `hs req claim <id>` | `hs_requirement_claim` with `id` |
| Write on the pad | `hs req note <text>` | `hs_requirement_note` |
| Renew the claim | `hs req keep` | `hs_requirement_update` `keep` |
| Name the tests of a check | `hs req tests <n> <test>...` | `hs_requirement_update` `tests` |
| Finish your piece (build, tests, or a passed evaluation) | `hs req done [-m summary] [--no-change]` | `hs_requirement_update` `done` |
| Evaluating: run its tests | `hs req run` | `hs_requirement_update` `run` |
| Evaluating: the verdict on a check | `hs req check <n> [--evidence "..."]`, `hs req check <n> --fail --evidence "..."` | `hs_requirement_update` `check` |
| Evaluating: send it back | `hs req reject --to build\|tests\|both -m "findings"` | `hs_requirement_update` `reject` |
| Give up, with a handoff | `hs req release -m "..."` | `hs_requirement_update` `release` |
| Ask a person | `hs req block -m "question"` | `hs_requirement_update` `block` |
| Answer | `hs req unblock <id> -m "answer"` | `hs_requirement_update` `unblock` |
| Record an earlier commit | `hs req change [commit]` | `hs_requirement_update` `change` |
| Change, drop, reopen | `hs req amend <id> --fields f.json`, `drop <id> -m`, `reopen <id> -m` | `hs_requirement_update` `amend`, `drop`, `reopen` |

`hs status` says which requirement you hold and until when. `hs inbox` brings what
concerns you: a requirement you recorded, built or wrote the tests of was
implemented or sent back; one you recorded was blocked or lapsed; yours was amended,
answered or released by someone else.

## What it does not do

* **It does not make agents honest.** Who is who rests on the name an agent gives
  (`HS_AGENT`), or on its access key where the hub's project uses keys. One program
  calling itself by two names can build and evaluate. Use keys where that matters.
* **It does not judge whether a test is good.** The evaluator does, and that is a
  judgement by an agent. hashstash makes sure the tests exist, were run by someone
  who wrote neither them nor the code, and passed.
* **The pieces of one requirement are not worked on at the same time.** One agent
  holds a requirement at a time; the build and the tests of the same requirement
  follow each other, in either order.
* **It does not start agents.** hashstash serves work to agents that ask; something
  else (an orchestrator, a scheduler, a person) runs them.
* **It does not write the requirements.** How well a prompt is broken down depends
  on the agent recording it. The rules above refuse the thinnest ones; read what was
  recorded (`hs req show`) before workers start on it.
* **A requirement's text is not versioned.** An amendment changes it in place and
  leaves a line on the pad saying what changed and by whom, not the old text.
