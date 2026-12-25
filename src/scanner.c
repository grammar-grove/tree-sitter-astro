#define HTML_CASE_SENSITIVE_TAGS
#define HTML_CUSTOM_START_TAG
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
    RAW_ELEMENT_START_TAG_NAME,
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

static inline bool is_identifier_char(int32_t c) { return iswalnum(c) || c == '_' || c == '$'; }

// The JavaScript read so far, as far as it decides what a `/` or a `<` is.
typedef struct {
    int32_t last;     // the last character that is neither whitespace nor part of a comment, 0 at the start
    int32_t before;   // the character right in front of it, whitespace included
    int32_t previous; // the character just read
    char word[8];     // the identifier that ends at `last`
    unsigned length;
    bool is_property; // a `.` stands before that identifier
} Code;

static void code_read(Code *code, int32_t c) {
    if (!iswspace(c)) {
        if (is_identifier_char(c)) {
            if (!is_identifier_char(code->previous)) {
                code->length = 0;
                code->is_property = code->last == '.';
            }
            if (code->length < sizeof(code->word)) {
                code->word[code->length] = c < 0x80 ? (char)c : '?';
            }
            code->length++;
        }
        code->before = code->previous;
        code->last = c;
    }
    code->previous = c;
}

static bool ends_with_keyword(const Code *code) {
    // `size.default / 2` divides: a property may have the name of a keyword.
    if (code->is_property) {
        return false;
    }
    static const char *const KEYWORDS[] = {"await",  "case",  "default", "delete", "else",  "in",
                                           "new",    "of",    "return",  "throw",  "typeof", "void",
                                           "yield"};
    for (unsigned i = 0; i < sizeof(KEYWORDS) / sizeof(*KEYWORDS); i++) {
        if (strlen(KEYWORDS[i]) == code->length && strncmp(KEYWORDS[i], code->word, code->length) == 0) {
            return true;
        }
    }
    return false;
}

static bool regex_may_start(const Code *code) {
    int32_t c = code->last;
    if (c == 0) {
        return true;
    }
    if (is_identifier_char(c)) {
        return ends_with_keyword(code);
    }
    // `</p>` in the JSX of an attribute closes an element.
    if (c == '<' && code->previous == '<') {
        return false;
    }
    if ((c == '+' || c == '-') && code->before == c) {
        return false;
    }
    // `a! / 2` asserts in TypeScript; `!/x/` negates.
    if (c == '!' && (is_identifier_char(code->before) || code->before == ')' || code->before == ']')) {
        return false;
    }
    return c < 0x80 && strchr("(,=:[?;{&|+-*%^~!<>", (int)c) != NULL;
}

// Consumes a regular expression after its opening slash. It cannot span lines.
static void skip_regex(TSLexer *lexer) {
    bool in_class = false;
    while (!lexer->eof(lexer) && lexer->lookahead != '\n' && lexer->lookahead != '\r') {
        int32_t c = lexer->lookahead;
        advance(lexer);
        if (c == '\\') {
            if (lexer->lookahead != '\n' && lexer->lookahead != '\r') {
                advance(lexer);
            }
        } else if (c == '[') {
            in_class = true;
        } else if (c == ']') {
            in_class = false;
        } else if (c == '/' && !in_class) {
            return;
        }
    }
}

// What a `/`, already read, starts: a comment, a regular expression or nothing more.
static void skip_slash(TSLexer *lexer, Code *code) {
    if (lexer->lookahead == '/' || lexer->lookahead == '*') {
        skip_comment(lexer);
        code->previous = ' ';
    } else if (regex_may_start(code) && !(code->last == 0 && iswspace(lexer->lookahead))) {
        skip_regex(lexer);
        code_read(code, ')'); // a `/` after it divides
    } else {
        code_read(code, '/');
    }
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

    Code code = {0};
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
            code_read(&code, ')');
        } else {
            advance(lexer);
            if (c == '/') {
                skip_slash(lexer, &code);
            } else {
                code_read(&code, c);
            }
        }
    }
    return true;
}

// Consumes the JavaScript of an attribute, up to the unbalanced `}`.
static void skip_attribute_expression(TSLexer *lexer) {
    uint32_t braces = 0;
    Code code = {0};

    while (!lexer->eof(lexer)) {
        int32_t c = lexer->lookahead;
        if (c == '}' && braces == 0) {
            break;
        }
        if (is_js_quote(c)) {
            skip_js_string(lexer);
            code_read(&code, ')');
            continue;
        }
        advance(lexer);
        if (c == '/') {
            skip_slash(lexer, &code);
            continue;
        }
        if (c == '{') {
            braces++;
        } else if (c == '}') {
            braces--;
        }
        code_read(&code, c);
    }
}

static bool scan_attribute_expression(TSLexer *lexer) {
    lexer->result_symbol = ATTRIBUTE_JS_EXPR;
    skip_attribute_expression(lexer);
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
    Code code = {0};

    lexer->result_symbol = PERMISSIBLE_TEXT;
    while (!lexer->eof(lexer)) {
        int32_t c = lexer->lookahead;
        if (c == '}' && depth == 0) {
            break;
        }
        if (is_js_quote(c)) {
            skip_js_string(lexer);
            code_read(&code, ')');
        } else {
            advance(lexer);
            if (c == '/') {
                skip_slash(lexer, &code);
            } else {
                // `<` right after a name, as in `useState<string>`, is a type argument or a comparison.
                if (c == '<' && starts_markup(lexer->lookahead) &&
                    !(is_ascii_alpha(lexer->lookahead) && is_identifier_char(code.previous) &&
                      !ends_with_keyword(&code))) {
                    break;
                }
                if (c == '{') {
                    depth++;
                } else if (c == '}') {
                    depth--;
                }
                code_read(&code, c);
            }
        }
        has_text = true;
        lexer->mark_end(lexer);
        set_brace_depth(scanner, depth);
    }
    return has_text;
}

// Consumes the attributes of a start tag and its `>`, and reports whether `is:raw` is among them. A self-closing or
// unfinished tag has no content, and a `<` ends the search so that unfinished tags do not rescan the file.
static bool scan_has_is_raw(TSLexer *lexer) {
    static const char IS_RAW[] = "is:raw";
    bool found = false;
    bool slash = false;

    while (!lexer->eof(lexer)) {
        int32_t c = lexer->lookahead;
        if (c == '>') {
            advance(lexer);
            return found && !slash;
        }
        if (c == '<') {
            return false;
        }
        slash = c == '/';
        if (c == '{') {
            advance(lexer);
            skip_attribute_expression(lexer);
            advance(lexer);
        } else if (c == '=') {
            advance(lexer);
            while (iswspace(lexer->lookahead)) {
                advance(lexer);
            }
            int32_t quote = lexer->lookahead;
            if (quote == '"' || quote == '\'') {
                advance(lexer);
                while (!lexer->eof(lexer) && lexer->lookahead != quote) {
                    advance(lexer);
                }
                advance(lexer);
            } else if (quote == '`') {
                skip_template_string(lexer);
            } else if (quote != '{') {
                while (!lexer->eof(lexer) && !iswspace(lexer->lookahead) && lexer->lookahead != '>' &&
                       lexer->lookahead != '<') {
                    advance(lexer);
                }
            }
        } else if (c == '/' || c == '"' || c == '\'' || c == '`' || iswspace(c)) {
            advance(lexer);
        } else {
            unsigned length = 0;
            bool matches = true;
            while (!lexer->eof(lexer) && !iswspace(lexer->lookahead) && lexer->lookahead != '=' &&
                   lexer->lookahead != '>' && lexer->lookahead != '<' && lexer->lookahead != '/' &&
                   lexer->lookahead != '{') {
                matches = matches && length < sizeof(IS_RAW) - 1 && lexer->lookahead == IS_RAW[length];
                length++;
                advance(lexer);
            }
            found = found || (matches && length == sizeof(IS_RAW) - 1);
        }
    }
    return false;
}

// The name an end tag of this element is written with, or NULL where it is not known.
static const char *end_tag_name(const Tag *tag, uint32_t *size) {
    if (tag->type == CUSTOM) {
        // A name cut for being too long ends in a hash.
        *size = tag->custom_tag_name.size;
        return *size > 0 && *size < MAX_TAG_NAME_LENGTH ? tag->custom_tag_name.contents : NULL;
    }
    for (unsigned i = 0; i < sizeof(TAG_TYPES_BY_TAG_NAME) / sizeof(TagMapEntry); i++) {
        if (TAG_TYPES_BY_TAG_NAME[i].tag_type == tag->type) {
            *size = (uint32_t)strlen(TAG_TYPES_BY_TAG_NAME[i].tag_name);
            return TAG_TYPES_BY_TAG_NAME[i].tag_name;
        }
    }
    return NULL;
}

// Consumes the name of `tag` and reports whether a tag name ends right after it. Only an all-lowercase name is an
// HTML element, whose entry in the table is in capitals.
static bool scan_name_of(TSLexer *lexer, const Tag *tag) {
    uint32_t size = 0;
    const char *name = end_tag_name(tag, &size);
    if (name == NULL) {
        return false;
    }
    bool is_custom = tag->type == CUSTOM;
    uint32_t i = 0;
    while (i < size) {
        // A custom name is kept as UTF-8, and only its ASCII is compared.
        int32_t expected = (uint8_t)name[i];
        if (!is_custom && expected >= 'A' && expected <= 'Z') {
            expected += 'a' - 'A';
        }
        if (expected >= 0x80 || lexer->lookahead != expected) {
            return false;
        }
        advance(lexer);
        i++;
    }
    return lexer->eof(lexer) || iswspace(lexer->lookahead) || lexer->lookahead == '/' || lexer->lookahead == '>';
}

// Whether the end tag of `tag` follows. Without it the element is read as markup, which lets an ancestor's end tag
// close it. Another such element with `is:raw` ends the search, so that many unclosed ones do not take quadratic time.
static bool has_raw_end(TSLexer *lexer, const Tag *tag) {
    while (!lexer->eof(lexer)) {
        if (lexer->lookahead != '<') {
            advance(lexer);
            continue;
        }
        advance(lexer);
        bool closing = lexer->lookahead == '/';
        if (closing) {
            advance(lexer);
        }
        if (scan_name_of(lexer, tag)) {
            if (closing) {
                return true;
            }
            // `<p>` and `<li>` may be left open, so the next one ends the search whatever its attributes.
            if (scan_has_is_raw(lexer) || tag_has_optional_end(tag)) {
                return false;
            }
        }
    }
    return false;
}

// The content of an element with `is:raw`, up to its end tag.
static bool scan_is_raw_text(const Tag *tag, TSLexer *lexer) {
    bool has_text = false;

    lexer->result_symbol = RAW_TEXT;
    while (!lexer->eof(lexer)) {
        if (lexer->lookahead != '<') {
            advance(lexer);
            has_text = true;
            continue;
        }
        lexer->mark_end(lexer);
        advance(lexer);
        if (lexer->lookahead == '/') {
            advance(lexer);
            if (scan_name_of(lexer, tag)) {
                return has_text;
            }
        }
        has_text = true;
    }

    lexer->mark_end(lexer);
    return has_text;
}

static TSSymbol html_start_tag_symbol(const Tag *tag, TSLexer *lexer, const bool *valid_symbols) {
    if (tag->type == SCRIPT) {
        return SCRIPT_START_TAG_NAME;
    }
    if (tag->type == STYLE) {
        return STYLE_START_TAG_NAME;
    }
    uint32_t size = 0;
    if (valid_symbols[RAW_ELEMENT_START_TAG_NAME] && !tag_is_void(tag) && end_tag_name(tag, &size) != NULL &&
        scan_has_is_raw(lexer) && has_raw_end(lexer, tag)) {
        return RAW_ELEMENT_START_TAG_NAME;
    }
    return START_TAG_NAME;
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
        const Tag *tag = scanner->tags.size > 0 ? array_back(&scanner->tags) : NULL;
        if (tag != NULL && tag->type != SCRIPT && tag->type != STYLE) {
            return scan_is_raw_text(tag, lexer);
        }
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
