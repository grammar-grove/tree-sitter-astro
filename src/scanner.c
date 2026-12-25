#define HTML_CASE_SENSITIVE_TAGS
#define HTML_NO_ENTRY_POINTS
#include "html/scanner.c"

enum {
    HTML_INTERPOLATION_START = HTML_TOKEN_COUNT,
    HTML_INTERPOLATION_END,
    FRONTMATTER_JS_BLOCK,
    ATTRIBUTE_JS_EXPR,
    ATTRIBUTE_BACKTICK_STRING,
    PERMISSIBLE_TEXT,
    FRAGMENT_TAG_DELIM,
};

// Fragments and interpolations share the tag stack. Both are custom tags under names that no scanned tag can have: a
// fragment is ">", an interpolation "{" followed by the number of braces its JavaScript has open.
#define FRAGMENT_NAME '>'
#define INTERPOLATION_NAME '{'
#define INTERPOLATION_NAME_SIZE (1 + sizeof(uint32_t))

static void push_fragment(Scanner *scanner) {
    Tag tag = tag_new();
    tag.type = CUSTOM;
    array_push(&tag.custom_tag_name, FRAGMENT_NAME);
    array_push(&scanner->tags, tag);
}

static void push_interpolation(Scanner *scanner) {
    Tag tag = tag_new();
    tag.type = CUSTOM;
    array_push(&tag.custom_tag_name, INTERPOLATION_NAME);
    for (unsigned i = 0; i < sizeof(uint32_t); i++) {
        array_push(&tag.custom_tag_name, 0);
    }
    array_push(&scanner->tags, tag);
}

static Tag *top_tag_named(Scanner *scanner, char first, uint32_t size) {
    if (scanner->tags.size == 0) {
        return NULL;
    }
    Tag *tag = array_back(&scanner->tags);
    if (tag->type != CUSTOM || tag->custom_tag_name.size != size || tag->custom_tag_name.contents[0] != first) {
        return NULL;
    }
    return tag;
}

static uint32_t brace_depth(Scanner *scanner) {
    Tag *tag = top_tag_named(scanner, INTERPOLATION_NAME, INTERPOLATION_NAME_SIZE);
    uint32_t depth = 0;
    if (tag != NULL) {
        memcpy(&depth, &tag->custom_tag_name.contents[1], sizeof(depth));
    }
    return depth;
}

static void set_brace_depth(Scanner *scanner, uint32_t depth) {
    Tag *tag = top_tag_named(scanner, INTERPOLATION_NAME, INTERPOLATION_NAME_SIZE);
    if (tag != NULL) {
        memcpy(&tag->custom_tag_name.contents[1], &depth, sizeof(depth));
    }
}

// A quoted string, from its opening quote. It cannot span lines, so a stray quote does not take in the whole file.
static void skip_quoted_string(TSLexer *lexer) {
    int32_t quote = lexer->lookahead;
    advance(lexer);
    while (!lexer->eof(lexer) && lexer->lookahead != '\n') {
        int32_t c = lexer->lookahead;
        advance(lexer);
        if (c == quote) {
            return;
        }
        if (c == '\\') {
            advance(lexer);
        }
    }
}

// A comment, from the character after its `/`; does nothing if none starts there.
static void skip_comment(TSLexer *lexer) {
    if (lexer->lookahead == '/') {
        while (!lexer->eof(lexer) && lexer->lookahead != '\n') {
            advance(lexer);
        }
    } else if (lexer->lookahead == '*') {
        advance(lexer);
        while (!lexer->eof(lexer)) {
            int32_t c = lexer->lookahead;
            advance(lexer);
            if (c == '*' && lexer->lookahead == '/') {
                advance(lexer);
                return;
            }
        }
    }
}

// A template literal, from its opening backtick. Templates nest through `${`, so the braces open in each enclosing
// substitution are kept on the heap: recursion would overflow the stack on deeply nested input.
static void skip_template_string(TSLexer *lexer) {
    Array(uint32_t) braces = array_new();
    bool in_template = true;
    advance(lexer);
    while (!lexer->eof(lexer)) {
        int32_t c = lexer->lookahead;
        if (in_template) {
            advance(lexer);
            if (c == '\\') {
                advance(lexer);
            } else if (c == '`') {
                if (braces.size == 0) {
                    break;
                }
                in_template = false;
            } else if (c == '$' && lexer->lookahead == '{') {
                advance(lexer);
                array_push(&braces, 0);
                in_template = false;
            }
        } else if (c == '\'' || c == '"') {
            skip_quoted_string(lexer);
        } else {
            advance(lexer);
            if (c == '/') {
                skip_comment(lexer);
            } else if (c == '`') {
                in_template = true;
            } else if (c == '{') {
                (*array_back(&braces))++;
            } else if (c == '}') {
                if (*array_back(&braces) == 0) {
                    braces.size--;
                    in_template = true;
                } else {
                    (*array_back(&braces))--;
                }
            }
        }
    }
    array_delete(&braces);
}

static void skip_js_string(TSLexer *lexer) {
    if (lexer->lookahead == '`') {
        skip_template_string(lexer);
    } else {
        skip_quoted_string(lexer);
    }
}

static bool is_js_quote(int32_t c) { return c == '"' || c == '\'' || c == '`'; }

// The JavaScript of the frontmatter, up to the newline before the closing `---`.
static bool scan_frontmatter(TSLexer *lexer) {
    static const char END[] = "\n---";
    // The newline after the opening `---` has been skipped already.
    unsigned matched = 1;

    lexer->result_symbol = FRONTMATTER_JS_BLOCK;
    lexer->mark_end(lexer);
    while (!lexer->eof(lexer)) {
        if (matched == 0) {
            lexer->mark_end(lexer);
        }
        int32_t c = lexer->lookahead;
        if (c == END[matched]) {
            matched++;
            if (matched == sizeof(END) - 1) {
                return true;
            }
            advance(lexer);
            continue;
        }

        lexer->mark_end(lexer);
        matched = c == '\n' ? 1 : 0;
        if (is_js_quote(c)) {
            skip_js_string(lexer);
        } else {
            advance(lexer);
            if (c == '/') {
                skip_comment(lexer);
            }
        }
    }
    return true;
}

// The JavaScript of an attribute, up to the unbalanced `}`.
static bool scan_attribute_expression(TSLexer *lexer) {
    uint32_t braces = 0;

    lexer->result_symbol = ATTRIBUTE_JS_EXPR;
    while (!lexer->eof(lexer)) {
        int32_t c = lexer->lookahead;
        if (c == '}' && braces == 0) {
            break;
        }
        if (is_js_quote(c)) {
            skip_js_string(lexer);
            continue;
        }
        advance(lexer);
        if (c == '/') {
            skip_comment(lexer);
        } else if (c == '{') {
            braces++;
        } else if (c == '}') {
            braces--;
        }
    }
    lexer->mark_end(lexer);
    return true;
}

static bool is_ascii_alpha(int32_t c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

// Whether `<` followed by this character starts markup, by the rule of the Astro compiler.
static bool starts_markup(int32_t c) { return is_ascii_alpha(c) || c == '/' || c == '!' || c == '?' || c == '>'; }

// The JavaScript of an interpolation, up to markup or its closing brace.
static bool scan_permissible_text(Scanner *scanner, TSLexer *lexer) {
    uint32_t depth = brace_depth(scanner);
    bool has_text = false;

    lexer->result_symbol = PERMISSIBLE_TEXT;
    while (!lexer->eof(lexer)) {
        int32_t c = lexer->lookahead;
        if (c == '}' && depth == 0) {
            break;
        }
        if (is_js_quote(c)) {
            skip_js_string(lexer);
        } else {
            advance(lexer);
            if (c == '{') {
                depth++;
            } else if (c == '}') {
                depth--;
            } else if (c == '/') {
                skip_comment(lexer);
            } else if (c == '<' && starts_markup(lexer->lookahead)) {
                break;
            }
        }
        has_text = true;
        lexer->mark_end(lexer);
        set_brace_depth(scanner, depth);
    }
    return has_text;
}

static bool scan_astro(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols) {
    // Error recovery asks for every token at once. The JavaScript tokens run far ahead, so offering them at each
    // position it tries would take quadratic time.
    if (valid_symbols[FRONTMATTER_JS_BLOCK] && valid_symbols[ATTRIBUTE_JS_EXPR]) {
        return scan(scanner, lexer, valid_symbols);
    }

    if (valid_symbols[FRONTMATTER_JS_BLOCK] && scanner->tags.size == 0) {
        return scan_frontmatter(lexer);
    }

    if (valid_symbols[RAW_TEXT] && !valid_symbols[START_TAG_NAME] && !valid_symbols[END_TAG_NAME]) {
        return scan_raw_text(scanner, lexer);
    }

    if (valid_symbols[ATTRIBUTE_JS_EXPR]) {
        return scan_attribute_expression(lexer);
    }

    if (in_void_element(scanner, valid_symbols)) {
        return scan(scanner, lexer, valid_symbols);
    }

    if (valid_symbols[PERMISSIBLE_TEXT] && iswspace(lexer->lookahead)) {
        return scan_permissible_text(scanner, lexer);
    }
    while (iswspace(lexer->lookahead)) {
        skip(lexer);
    }

    switch (lexer->lookahead) {
        case '<':
            lexer->mark_end(lexer);
            advance(lexer);
            if (lexer->lookahead == '!') {
                advance(lexer);
                return valid_symbols[COMMENT] && scan_comment(lexer);
            }
            if (valid_symbols[IMPLICIT_END_TAG]) {
                return scan_implicit_end_tag(scanner, lexer);
            }
            if (starts_markup(lexer->lookahead)) {
                return false;
            }
            break;

        case '\0':
            if (valid_symbols[IMPLICIT_END_TAG]) {
                return scan_implicit_end_tag(scanner, lexer);
            }
            return false;

        case '/':
            if (valid_symbols[SELF_CLOSING_TAG_DELIMITER]) {
                return scan_self_closing_tag_delimiter(scanner, lexer);
            }
            break;

        case '{':
            if (valid_symbols[HTML_INTERPOLATION_START]) {
                advance(lexer);
                push_interpolation(scanner);
                lexer->result_symbol = HTML_INTERPOLATION_START;
                return true;
            }
            break;

        case '}':
            // Void elements end before the interpolation does.
            if (valid_symbols[IMPLICIT_END_TAG]) {
                return scan_implicit_end_tag(scanner, lexer);
            }
            if (valid_symbols[HTML_INTERPOLATION_END] && brace_depth(scanner) == 0 &&
                top_tag_named(scanner, INTERPOLATION_NAME, INTERPOLATION_NAME_SIZE) != NULL) {
                advance(lexer);
                pop_tag(scanner);
                lexer->result_symbol = HTML_INTERPOLATION_END;
                return true;
            }
            break;

        case '`':
            if (valid_symbols[ATTRIBUTE_BACKTICK_STRING]) {
                skip_template_string(lexer);
                lexer->mark_end(lexer);
                lexer->result_symbol = ATTRIBUTE_BACKTICK_STRING;
                return true;
            }
            break;

        case '>':
            if (valid_symbols[START_TAG_NAME] && valid_symbols[FRAGMENT_TAG_DELIM]) {
                advance(lexer);
                push_fragment(scanner);
                lexer->result_symbol = FRAGMENT_TAG_DELIM;
                return true;
            }
            if (valid_symbols[END_TAG_NAME]) {
                advance(lexer);
                if (top_tag_named(scanner, FRAGMENT_NAME, 1) != NULL) {
                    pop_tag(scanner);
                    lexer->result_symbol = FRAGMENT_TAG_DELIM;
                } else {
                    lexer->result_symbol = ERRONEOUS_END_TAG_NAME;
                }
                return true;
            }
            break;

        default:
            if ((valid_symbols[START_TAG_NAME] || valid_symbols[END_TAG_NAME]) && !valid_symbols[RAW_TEXT]) {
                return valid_symbols[START_TAG_NAME] ? scan_start_tag_name(scanner, lexer, valid_symbols)
                                                     : scan_end_tag_name(scanner, lexer);
            }
            // An end tag with no element open, as in HTML.
            if (valid_symbols[ERRONEOUS_END_TAG_NAME] && !valid_symbols[RAW_TEXT] && scanner->tags.size == 0) {
                return scan_end_tag_name(scanner, lexer);
            }
    }

    return valid_symbols[PERMISSIBLE_TEXT] && scan_permissible_text(scanner, lexer);
}

void *tree_sitter_astro_external_scanner_create() { return ts_calloc(1, sizeof(Scanner)); }

bool tree_sitter_astro_external_scanner_scan(void *payload, TSLexer *lexer, const bool *valid_symbols) {
    return scan_astro((Scanner *)payload, lexer, valid_symbols);
}

unsigned tree_sitter_astro_external_scanner_serialize(void *payload, char *buffer) {
    return serialize((Scanner *)payload, buffer);
}

void tree_sitter_astro_external_scanner_deserialize(void *payload, const char *buffer, unsigned length) {
    deserialize((Scanner *)payload, buffer, length);
}

void tree_sitter_astro_external_scanner_destroy(void *payload) { destroy((Scanner *)payload); }
