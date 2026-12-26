---
title: Docs page structure
headerTitle: Docs page structure
linkTitle: Docs page structure
description: Overview of the Markdown structure of YugabyteDB documentation pages
menu:
  stable:
    identifier: docs-page-structure
    parent: docs-edit
    weight: 2914
type: docs
---

## Structure of a documentation page

All documentation pages must start with frontmatter as shown below.

```yaml
---
title: SEO-Title-Browser-Tab-Title
headerTitle: Doc-Page-Title
linkTitle: Navigation-Link
description: SEO-Meta-Description
headcontent: Brief-description
image: Icon-For-Page-Title # Rarely used
menu:
  stable:
    identifier: page-identifier
    parent: parent-page-identifier
    weight: number-to-decide-display-order
type: docs
showRightNav: true
rightNav:
  showH4: true
---
```

### Mandatory frontmatter attributes

| Field name | Description |
| :--------- | :---------- |
| `title` | Title text to display in browser tab and search engine results. This should be unique to the page. |
| `headerTitle` | Title text to appear as the page title |
| `linkTitle` | Title text to display in the navigation bar and breadcrumbs |
| `description` | Description text to display in search results. This should be unique to the page. |
| `headcontent` | Subtitle text below the headerTitle |
| `menu` | Needs a menu name as defined in `menus.toml`. |
| `identifier` | ID for the page. The page identifier must be unique within the scope of the menu. |
| `parent` | The page's parent in the left nav. Required unless the page is a top-level page. |
| `weight` | Determines menu ordering. Pages of lower weight display higher in the menu. Entries of equal weight are ordered alphabetically. |
| `type` | Must be `docs` or `indexpage`. See [types of pages](#types-of-pages). |

### Optional frontmatter attributes

| Field name | Default | Description |
| :--------: | :-----: | :---------- |
| `image` | N/A | Optional icon displayed next to the title (index pages only) |
| `layout` | (depends) | On pages of `type: indexpage` (where the filename is _not_ `_index.*`), set `layout: list` to get Hugo to render the page `image`. You may also need to set `layout: single` on files of `type: docs` with a name of `_index.*` to force Hugo to render them as regular pages. |
| `showRightNav` | (depends) | Controls display of the TOC on the right. For pages of `type: docs`, default is true. For pages of `type: indexpage`, default is false. |
| `rightNav:` > `hideH4` | `false` | Controls whether H4 elements show up in the TOC on the right. Set this to `true` to show only heading levels 2 and 3 in the right nav. |

## Types of pages

There are two different types of documentation pages: index pages, and content pages.

**Index pages** have links to subtopics in a topic. These pages are generally named `_index.html` or `_index.md`, and have `type: indexpage` in their frontmatter.

**Content pages** contain information about topics. These pages are named in the format `my-docs-page.md`, and have `type: docs` in their frontmatter.

## Community-submitted integration guides

Integration guides contributed by the community, and not tested by Yugabyte, are listed under "Community submitted" in [Integrations](/stable/integrations/). Most are submitted by the people who make the tool. Readers find these tools through the YugabyteDB docs and often give them database credentials, so reviewers decide whether to accept a guide, and Yugabyte may update or remove one at any time.

### Acceptance

Reviewers weigh the following when deciding whether to accept a guide:

- **Maturity**: how long the tool has been publicly released, and whether it is actively maintained.
- **Adoption beyond the author**: contributors, issues, and users other than the person submitting the guide.
- **Maintainers**: whether the tool depends on a single person.
- **License**: the license of everything the guide has readers install or run, not just the main package. A guide for a tool with a proprietary or paid component must say so (see [Content](#content)).
- **Access to data**: tools that hold database credentials, run as a hosted service, or give AI assistants or agents access to the database (for example, MCP servers) get more scrutiny than tools that only connect when a person uses them (see [AI and MCP tools](#ai-and-mcp-tools)).

Reviewers also remove claims the guide can't back up, such as statements that the tool is read-only or secure, or performance numbers that weren't measured against YugabyteDB.

### Content

A community guide must do the following:

1. Say who contributed it, in the introduction, if the author makes, maintains, or works for the tool. For example, "This guide was contributed by the DBine maintainers."

1. Say what the tool costs, in the introduction, if it is a paid product or if any component the guide installs needs a paid license for some users.

1. Name the version of the tool the guide was written for, for example "This guide was last updated for Example Studio 1.2.0." A hosted service doesn't need a version.

1. Pin a version in commands that download and run code straight from a registry or URL, such as `pip`, `uvx`, `npx`, and `docker run`. For example, use `image:2.3.0` and `package==1.2.3`, not `image:latest`, or `uvx package` and `npx package` without a version. Never use `curl ... | sh`. Desktop applications installed through an operating system package manager, such as winget, Homebrew, Snap, or apt, don't need a pinned version.

1. For a hosted tool, say how it meets the YugabyteDB Aeon TLS requirement and which IP addresses to add to the allow list.

### AI and MCP tools

A tool that gives an AI assistant or agent access to the database, such as an MCP server, acts with the database privileges it connects with. Prompts in the data it reads can steer it, and many clients can auto-approve its tool calls. Approval prompts, query checks, and read-only modes in the tool help, but the database role is the control that holds.

- If a guide only mentions the tool's AI or MCP features, either remove the mention or add a sentence telling readers to connect with a read-only database user rather than rely on the tool's approval prompts.
- If a guide sets up the AI or MCP features, it must also do the following:
  - Tell readers to connect with a read-only or least-privilege user, and link to [Grant privileges](/stable/secure/authorization/ysql-grant-permissions/) rather than repeating `GRANT` syntax.
  - Say that the schema and the query results the agent reads are sent to the reader's AI model provider.
  - Recommend trying it on a non-production database or a copy first.
  - Describe safety features by what enforces them. "Runs each query in a `READ ONLY` transaction, which YugabyteDB enforces" is acceptable; "read-only" or "safe" alone is not.

### Format

A community guide must also do the following:

1. Add the community tag to the front matter:

    ```yaml
    tags:
      feature: community
    ```

1. Add the community note directly after the front matter:

    ```md
    {{</* readfile "/stable/integrations/tools/include-community-note.md" */>}}
    ```

1. List the guide in [Integrations](/stable/integrations/) with Support type "Community", and in the section's landing page (for example, [GUI clients](/stable/integrations/tools/)).
Outbound links on community pages are rendered with `rel="nofollow"` automatically, based on the community tag, so a listing doesn't pass search ranking to the tool's site.
