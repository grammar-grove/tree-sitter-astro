// Vendored from https://github.com/grammar-grove/tree-sitter-html (grammar.js) ~keep
// at 3ec486401e0991a83e4067c69b1fab5d72e661a9 by grammar-grove's grammars:sync. Do not edit: change grammar.js. ~keep
// Copyright (c) 2014 Max Brunsfeld ~keep
// Copyright (c) 2026 Grammar Grove contributors ~keep
// MIT license, see ../LICENSE. ~keep

/**
 * @file HTML grammar for tree-sitter
 * @author Max Brunsfeld <maxbrunsfeld@gmail.com>
 * @author Amaan Qureshi <amaanq12@gmail.com>
 * @license MIT
 */

/// <reference types="tree-sitter-cli/dsl" />
// @ts-check

// A character reference inside an attribute value. A named one needs its `;` there, so that the `&y=` of a query
// string stays text.
const ATTRIBUTE_ENTITY = /&(#([xX][0-9a-fA-F]{1,6}|[0-9]{1,7});?|[A-Za-z][A-Za-z0-9]{0,31};)/;

module.exports = grammar({
  name: "html",

  extras: (_) => [/\s+/],

  externals: ($) => [
    $._start_tag_name,
    $._script_start_tag_name,
    $._style_start_tag_name,
    $._end_tag_name,
    $.erroneous_end_tag_name,
    "/>",
    $._implicit_end_tag,
    $.raw_text,
    $.comment,
    $._rcdata_start_tag_name,
    $._rcdata_text,
    // `<![CDATA[ … ]]>`, as found in SVG and MathML.
    $.cdata,
  ],

  rules: {
    document: ($) => repeat($._node),

    doctype: ($) => seq("<!", alias($._doctype, "doctype"), /[^>]+/, ">"),

    _doctype: (_) => /[Dd][Oo][Cc][Tt][Yy][Pp][Ee]/,

    _node: ($) =>
      choice(
        $._space,
        $.doctype,
        $.processing_instruction,
        $.cdata,
        $.comment,
        $.entity,
        $.text,
        $.element,
        $.script_element,
        $.style_element,
        $.erroneous_end_tag,
      ),

    // `<?xml … ?>` and `<?php … ?>`. It holds no `<`, so that an unclosed one does not rescan the rest of the file.
    processing_instruction: (_) => /<\?([^?<]|\?+[^?<>])*\?+>/,

    element: ($) =>
      choice(
        seq($.start_tag, repeat($._node), choice($.end_tag, $._implicit_end_tag)),
        // `<title>` and `<textarea>` hold text and character references only.
        seq(alias($.rcdata_start_tag, $.start_tag), repeat(choice(alias($._rcdata_text, $.text), $.entity)), $.end_tag),
        $.self_closing_tag,
      ),

    script_element: ($) => seq(alias($.script_start_tag, $.start_tag), optional($.raw_text), $.end_tag),

    style_element: ($) => seq(alias($.style_start_tag, $.start_tag), optional($.raw_text), $.end_tag),

    start_tag: ($) => seq("<", alias($._start_tag_name, $.tag_name), repeat($.attribute), ">"),

    script_start_tag: ($) => seq("<", alias($._script_start_tag_name, $.tag_name), repeat($.attribute), ">"),

    style_start_tag: ($) => seq("<", alias($._style_start_tag_name, $.tag_name), repeat($.attribute), ">"),

    rcdata_start_tag: ($) => seq("<", alias($._rcdata_start_tag_name, $.tag_name), repeat($.attribute), ">"),

    // `<script />` and `<style />` are what SVG and XHTML write for an empty one.
    self_closing_tag: ($) =>
      seq(
        "<",
        alias(
          choice($._start_tag_name, $._rcdata_start_tag_name, $._script_start_tag_name, $._style_start_tag_name),
          $.tag_name,
        ),
        repeat($.attribute),
        "/>",
      ),

    end_tag: ($) => seq("</", alias($._end_tag_name, $.tag_name), ">"),

    erroneous_end_tag: ($) => seq("</", $.erroneous_end_tag_name, ">"),

    attribute: ($) => seq($.attribute_name, optional(seq("=", choice($.attribute_value, $.quoted_attribute_value)))),

    // Not starting with `&`, which continues an unquoted value.
    attribute_name: (_) => /[^<>"'/=\s&][^<>"'/=\s]*/,

    // An unquoted value runs to whitespace or `>`.
    attribute_value: ($) =>
      seq(
        choice(/[^<>"'=\s&][^>\s&]*/, "&", alias(token(ATTRIBUTE_ENTITY), $.entity)),
        // Lexical precedence: these must win over the longer attribute name that could start at the same place.
        repeat(
          choice(
            token.immediate(prec(1, /[^>\s&]+/)),
            token.immediate(prec(1, "&")),
            alias(token.immediate(prec(1, ATTRIBUTE_ENTITY)), $.entity),
          ),
        ),
      ),

    // An entity can be named, numeric (decimal), or numeric (hexacecimal). The
    // longest entity name is 31 characters long, and the HTML spec says that
    // no more will ever be added.
    entity: (_) => /&(#([xX][0-9a-fA-F]{1,6}|[0-9]{1,7})|[A-Za-z][A-Za-z0-9]{0,31});?/,

    quoted_attribute_value: ($) =>
      choice(
        seq("'", optional(alias($._single_quoted_value, $.attribute_value)), "'"),
        seq('"', optional(alias($._double_quoted_value, $.attribute_value)), '"'),
      ),

    _single_quoted_value: ($) =>
      repeat1(
        choice(token.immediate(/[^'&]+/), token.immediate("&"), alias(token.immediate(ATTRIBUTE_ENTITY), $.entity)),
      ),

    _double_quoted_value: ($) =>
      repeat1(
        choice(token.immediate(/[^"&]+/), token.immediate("&"), alias(token.immediate(ATTRIBUTE_ENTITY), $.entity)),
      ),

    // Text keeps the whitespace around it; whitespace alone is not text. An `&` that cannot start a character
    // reference is text, and so is a `<` that cannot start a tag, as in `a < b`.
    // The leading whitespace is a token of its own: as part of the text token, the lexer would also give it to a `<`
    // that follows whitespace alone, and every node opening there would start too early.
    text: ($) =>
      prec.right(
        1,
        choice(
          seq(
            optional($._space),
            token(
              /([^<&\s]|&([^A-Za-z#<&]|#[^0-9xX<&])|<+([^\p{L}!\/?<&]|&([^A-Za-z#<&]|#[^0-9xX<&])))([^<&]|&([^A-Za-z#<&]|#[^0-9xX<&])|<+([^\p{L}!\/?<&]|&([^A-Za-z#<&]|#[^0-9xX<&])))*/,
            ),
          ),
          seq(optional($._space), "&"),
        ),
      ),

    // Not the pattern of `extras`, which would make whitespace a token inside tags too.
    _space: (_) => /[\s]+/,
  },
});
