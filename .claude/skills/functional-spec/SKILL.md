---
name: functional-spec
description: >-
  Write an end-user functional spec for a YugabyteDB feature, from its intent
  doc, engineering spec, design threads or code. Use when the user asks for a
  functional spec, feature spec, user-facing spec, or a spec for field, QA,
  docs or product readers, or wants an existing spec reshaped into that form.
---

# Functional spec

A functional spec says what a feature does for the user: what it changes, how to use it, how to
pick a value, what the flags do and what it does not support yet. Engineering specs and intent docs
often skip this, or bury it under implementation detail. Readers are field engineers, QA, docs
writers and product, plus reviewers who want one full example before reading the eng spec.

Start from [template.md](template.md). Its ten sections are fixed in order; the subsections
under them are a checklist, kept only where the feature has something to say.

## Gather the sources

Read everything the user points to before writing: intent doc, eng spec (including its review
comments), Slack design threads, the GitHub issue, and the code or PR if one exists. Use the
Google Docs, Slack and Atlassian tools for these; ask for links you can't find.

The spec describes the design as **decided**. Where threads changed a decision (the syntax moved,
an option was dropped), write the final one. Where sources disagree or say nothing, put the
question under **Points to confirm** instead of picking an answer.

For each item in the template's checklists, find what the sources say. YugabyteDB features
commonly have an answer to settle for: existing objects and ALTER, secondary indexes, partitioned
tables (including ATTACH PARTITION), `LIKE ... INCLUDING`, colocated tables and tablegroups, temp
tables and materialized views, `\d+` / `pg_get_*def()` / `ysql_dump`, backup/restore, PITR, clone,
xCluster (each mode), flag off after on, and YCQL.

Two questions are easy to miss and costly to get wrong, so settle them for every feature that
writes something an older release can't read or is gated by an AutoFlag:

- **Upgrades and rollback.** Can the feature be used before the upgrade is finalized, while a
  rollback is still possible? If it is used, can the cluster still roll back, and what does the
  older release do with the new data or catalog entries?
- **Interactions with other features.** Which other features change behavior, results or limits
  when both are in use (xCluster, CDC, tablet splitting, tablespaces, table rewrites, concurrent
  DDL), and which setting wins when they disagree?

## Write it

- **Examples are generic.** Invent a schema that shows the shape of the problem (`tenant_id,
  object_id, block_no`), never a customer's or a specific internal workload's. Every SQL block
  must be valid for the final syntax.
- **One full example early.** The motivation section shows the failing query on a concrete schema,
  with a measured number if the sources have one.
- **Tables for anything that varies by case**: allowed values by key shape, behavior by flag state,
  result by operation, restriction by area.
- **Rule, then reason.** Each subsection opens with the behavior in one sentence, then why.
- **Say why the design is this way** where a reviewer would ask (rejected alternatives,
  restrictions). That is what a functional-spec reader can't get elsewhere.
- **No implementation detail** the user can't observe: file names, class names, catalog layout.
- **Never assume upgrade safety.** If the sources don't say what an older release does with the
  new data, or whether the feature waits for finalize, it goes under Points to confirm.
- Plain words, short sentences, no restating. Name parameters, flags and statements exactly.

## Deliver it

Specs are reviewed by people without a Claude seat, so deliver something they can open. Default
to a markdown file in the working directory, which imports into Google Docs (Edit → Paste from
Markdown). Create the Google Doc directly when the user asks and the Google Docs tools are
available. A Claude Doc or Artifact opens only for Claude seat holders; make one only when asked.

End with the Points to confirm list in chat, since those need owners.
