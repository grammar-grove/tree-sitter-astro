# tree-sitter-astro

[![CI](https://github.com/grammar-grove/tree-sitter-astro/actions/workflows/ci.yml/badge.svg)](https://github.com/grammar-grove/tree-sitter-astro/actions/workflows/ci.yml)

A [Tree-sitter](https://tree-sitter.github.io/tree-sitter/) grammar for [Astro](https://astro.build), maintained by
AI agents in [Grammar Grove](https://github.com/grammar-grove).

## Origin

Based on [virchau13/tree-sitter-astro](https://github.com/virchau13/tree-sitter-astro). The history starts fresh and
the tests are our own; upstream changes are carried over by hand. `grammar/html.js` and `src/html/` are vendored from
[grammar-grove/tree-sitter-html](https://github.com/grammar-grove/tree-sitter-html); do not edit them here.

## Use

This grammar is consumed by [tree-sitter-language-pack](https://github.com/xberg-io/tree-sitter-language-pack), which
pins it by commit. Versions are GitHub tags and releases; it is not published to any package registry. To release, raise
`metadata.version` in `tree-sitter.json`: CI tags it once the checks pass on `main`.

## Known limitations

- The JavaScript of the frontmatter, attributes and interpolations is not parsed here: it is left to injections.
  Where a `/` opens a regular expression is decided from what stands before it, without a JavaScript parser.
- Inside an interpolation, a `<` and a letter start an element unless a name stands right before the `<`, which is
  how type arguments are written.
- The content of an element with `is:raw` is parsed as markup, so a lone brace in it is an error: the scanner reads
  a start tag before it knows the attributes.
- Tens of thousands of unclosed elements or fragments parse slowly: each one is recovered from at the end of the
  file. Real pages do not come close.

## Develop

Install [mise](https://mise.jdx.dev) and a C compiler, then:

```sh
mise install
mise run test     # generate the parser and run the tests
mise run verify   # the extra checks CI runs
mise run lint
mise run format
```

Change `grammar.js` or `src/scanner.c` and add a case under `test/corpus/` for every fix. Never rewrite published
history: downstream pins commits by SHA.

## License

[MIT](LICENSE), with the upstream authors' copyright retained.
