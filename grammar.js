/**
 * @file Astro grammar for tree-sitter
 * @author Vir Chaudhury <virchau13@hexular.net>
 * @author Amaan Qureshi <amaanq12@gmail.com>
 * @license MIT
 */

/// <reference types="tree-sitter-cli/dsl" />
// @ts-check

const HTML = require("./grammar/html");

module.exports = grammar(HTML, {
  name: "astro",

  externals: ($, original) =>
    original.concat([
      $._html_interpolation_start,
      $._html_interpolation_end,
      $.frontmatter_js_block,
      $.attribute_js_expr,
      $.attribute_backtick_string,
      $.permissible_text,
      $._fragment_tag_delim,
      $._raw_element_start_tag_name,
    ]),

  rules: {
    document: ($) => seq(optional($.frontmatter), repeat($._node)),

    // HTML's `entity` stays part of the text.
    _node: ($) =>
      choice(
        $.doctype,
        $.comment,
        $.text,
        $.element,
        $.script_element,
        $.style_element,
        $.erroneous_end_tag,
        $.html_interpolation,
      ),

    // The content of an interpolation. Braces in the JavaScript around elements belong to `permissible_text`.
    _node_with_permissible_text: ($) =>
      choice($.doctype, $.comment, $.element, $.script_element, $.style_element, $.permissible_text),

    // `<title>` and `<textarea>` take interpolations, so HTML's raw character data does not apply.
    element: ($) =>
      choice(
        seq($.start_tag, repeat($._node), choice($.end_tag, $._implicit_end_tag)),
        // The content of an element with `is:raw` is text, as in `<code is:raw>{</code>`.
        seq(alias($.raw_element_start_tag, $.start_tag), optional($.raw_text), $.end_tag),
        $.self_closing_tag,
      ),

    raw_element_start_tag: ($) => seq("<", alias($._raw_element_start_tag_name, $.tag_name), repeat($.attribute), ">"),

    self_closing_tag: ($) => seq("<", alias($._start_tag_name, $.tag_name), repeat($.attribute), "/>"),

    // `<>` and `</>` are fragments.
    start_tag: ($) =>
      seq(
        "<",
        choice(seq(alias($._start_tag_name, $.tag_name), repeat($.attribute), ">"), alias($._fragment_tag_delim, ">")),
      ),

    end_tag: ($) => seq("</", choice(seq(alias($._end_tag_name, $.tag_name), ">"), alias($._fragment_tag_delim, ">"))),

    frontmatter: ($) => seq(token(prec(1, "---")), optional($.frontmatter_js_block), "---"),

    attribute: ($, original) =>
      choice(
        original,
        seq($.attribute_name, "=", choice($.attribute_interpolation, $.attribute_backtick_string)),
        // `<div {...attributes} />`
        $.attribute_interpolation,
      ),

    attribute_interpolation: ($) => seq(token(prec(1, "{")), $.attribute_js_expr, "}"),

    html_interpolation: ($) =>
      seq(
        alias($._html_interpolation_start, "{"),
        repeat($._node_with_permissible_text),
        alias($._html_interpolation_end, "}"),
      ),

    self_closing_script_tag: ($) => seq("<", alias($._script_start_tag_name, $.tag_name), repeat($.attribute), "/>"),

    self_closing_style_tag: ($) => seq("<", alias($._style_start_tag_name, $.tag_name), repeat($.attribute), "/>"),

    script_element: ($, original) => choice(original, alias($.self_closing_script_tag, $.self_closing_tag)),

    style_element: ($, original) => choice(original, alias($.self_closing_style_tag, $.self_closing_tag)),

    // Braces can only be written as character references. A `<` that starts no markup is text.
    text: (_) => /([^<{}\s]|<+[^A-Za-z!\/?<>{}])(([^<{}]|<+[^A-Za-z!\/?<>{}])*([^<{}\s]|<+[^A-Za-z!\/?<>{}]))?/,
  },
});
