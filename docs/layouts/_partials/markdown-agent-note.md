{{- /* Adds a one-line pointer to /retrieve under the front matter of a page's
     own .md copy. Not part of markdown-page.md, which llms-full.txt reuses
     for every page and would then repeat the line once per page. */ -}}
{{- $note := "> For AI agents: search these docs with GET https://docs.yugabyte.com/retrieve?q=<question>. Index: https://docs.yugabyte.com/llms.txt" -}}
{{- replaceRE `(?s)^(---\n.*?\n---\n)\n` (printf "${1}\n%s\n\n" $note) . 1 -}}
