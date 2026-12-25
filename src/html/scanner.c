// Vendored from https://github.com/grammar-grove/tree-sitter-html (src/scanner.c) ~keep
// at 3ec486401e0991a83e4067c69b1fab5d72e661a9 by grammar-grove's grammars:sync. Do not edit: change grammar.js. ~keep
// Copyright (c) 2014 Max Brunsfeld ~keep
// Copyright (c) 2026 Grammar Grove contributors ~keep
// MIT license, see ../LICENSE. ~keep

// Grammars that extend HTML include this file. Before including it they may define:
//   HTML_CASE_SENSITIVE_TAGS    keep the case of tag names, so `<Input>` is a component and not a void element
//   HTML_ANY_CASE_END_TAGS      with case-sensitive names, let `</Div>` close `<div>`
//   HTML_CUSTOM_START_TAG       define html_start_tag_symbol themselves, after including this file
//   HTML_NO_ENTRY_POINTS        supply their own tree_sitter_<name>_external_scanner_* functions
// Their external tokens follow HTML_TOKEN_COUNT, in the order of the grammar's `externals`.

#include "tag.h"
#include "tree_sitter/parser.h"

#include <wctype.h>

enum TokenType {
    START_TAG_NAME,
    SCRIPT_START_TAG_NAME,
    STYLE_START_TAG_NAME,
    END_TAG_NAME,
    ERRONEOUS_END_TAG_NAME,
    SELF_CLOSING_TAG_DELIMITER,
    IMPLICIT_END_TAG,
    RAW_TEXT,
    COMMENT,
    RCDATA_START_TAG_NAME,
    RCDATA_TEXT,
    CDATA,
    HTML_TOKEN_COUNT,
};

// Longer names are cut to this, their last four bytes replaced by a hash of the whole name.
#define MAX_TAG_NAME_LENGTH UINT8_MAX

// Browsers stop nesting at this depth too: deeper elements become siblings. The stack is copied for every token, so
// unclosed elements would otherwise take quadratic time.
#define MAX_TAG_DEPTH 512

typedef struct {
    Array(Tag) tags;
} Scanner;

static inline void advance(TSLexer *lexer) { lexer->advance(lexer, false); }

static inline void skip(TSLexer *lexer) { lexer->advance(lexer, true); }

static unsigned serialize(Scanner *scanner, char *buffer) {
    // A derived grammar can push entries that the depth limit does not see, so the count is bounded here too.
    uint16_t tag_count = scanner->tags.size > 2 * MAX_TAG_DEPTH ? 2 * MAX_TAG_DEPTH : scanner->tags.size;
    uint16_t serialized_tag_count = 0;

    unsigned size = sizeof(tag_count);
    memcpy(&buffer[size], &tag_count, sizeof(tag_count));
    size += sizeof(tag_count);

    for (; serialized_tag_count < tag_count; serialized_tag_count++) {
        Tag tag = scanner->tags.contents[serialized_tag_count];
        if (tag.type == CUSTOM) {
            unsigned name_length = tag.custom_tag_name.size;
            if (name_length > MAX_TAG_NAME_LENGTH) {
                name_length = MAX_TAG_NAME_LENGTH;
            }
            if (size + 2 + name_length >= TREE_SITTER_SERIALIZATION_BUFFER_SIZE) {
                break;
            }
            buffer[size++] = (char)tag.type;
            buffer[size++] = (char)name_length;
            if (name_length > 0) {
                memcpy(&buffer[size], tag.custom_tag_name.contents, name_length);
            }
            size += name_length;
        } else {
            if (size + 1 >= TREE_SITTER_SERIALIZATION_BUFFER_SIZE) {
                break;
            }
            buffer[size++] = (char)tag.type;
        }
    }

    memcpy(&buffer[0], &serialized_tag_count, sizeof(serialized_tag_count));
    return size;
}

static void deserialize(Scanner *scanner, const char *buffer, unsigned length) {
    for (unsigned i = 0; i < scanner->tags.size; i++) {
        tag_free(&scanner->tags.contents[i]);
    }
    array_clear(&scanner->tags);

    if (length > 0) {
        unsigned size = 0;
        uint16_t tag_count = 0;
        uint16_t serialized_tag_count = 0;

        memcpy(&serialized_tag_count, &buffer[size], sizeof(serialized_tag_count));
        size += sizeof(serialized_tag_count);

        memcpy(&tag_count, &buffer[size], sizeof(tag_count));
        size += sizeof(tag_count);

        array_reserve(&scanner->tags, tag_count);
        if (tag_count > 0) {
            unsigned iter = 0;
            for (iter = 0; iter < serialized_tag_count; iter++) {
                Tag tag = tag_new();
                tag.type = (TagType)(uint8_t)buffer[size++];
                if (tag.type == CUSTOM) {
                    uint16_t name_length = (uint8_t)buffer[size++];
                    if (name_length > 0) {
                        array_reserve(&tag.custom_tag_name, name_length);
                        tag.custom_tag_name.size = name_length;
                        memcpy(tag.custom_tag_name.contents, &buffer[size], name_length);
                        size += name_length;
                    }
                }
                array_push(&scanner->tags, tag);
            }
            // add zero tags if we didn't read enough, this is because the
            // buffer had no more room but we held more tags.
            for (; iter < tag_count; iter++) {
                array_push(&scanner->tags, tag_new());
            }
        }
    }
}

static bool is_tag_name_char(int32_t c) {
    return iswalnum(c) || c == '-' || c == ':' || c == '.' || c == '_' || (c >= 0x80 && !iswspace(c));
}

static void push_utf8(String *string, int32_t c) {
    if (c < 0x80) {
        array_push(string, (char)c);
    } else if (c < 0x800) {
        array_push(string, (char)(0xC0 | (c >> 6)));
        array_push(string, (char)(0x80 | (c & 0x3F)));
    } else if (c < 0x10000) {
        array_push(string, (char)(0xE0 | (c >> 12)));
        array_push(string, (char)(0x80 | ((c >> 6) & 0x3F)));
        array_push(string, (char)(0x80 | (c & 0x3F)));
    } else {
        array_push(string, (char)(0xF0 | ((c >> 18) & 0x07)));
        array_push(string, (char)(0x80 | ((c >> 12) & 0x3F)));
        array_push(string, (char)(0x80 | ((c >> 6) & 0x3F)));
        array_push(string, (char)(0x80 | (c & 0x3F)));
    }
}

// HTML folds the case of ASCII letters only.
static String scan_tag_name(TSLexer *lexer) {
    String tag_name = array_new();
    uint32_t hash = 2166136261U;
    // A name starts with a letter or digit; `<-` and `<.` are not tags.
    if (!iswalnum(lexer->lookahead)) {
        return tag_name;
    }
    while (is_tag_name_char(lexer->lookahead)) {
        int32_t c = lexer->lookahead;
#ifndef HTML_CASE_SENSITIVE_TAGS
        if (c >= 'a' && c <= 'z') {
            c -= 'a' - 'A';
        }
#endif
        hash = (hash ^ (uint32_t)c) * 16777619U;
        if (tag_name.size <= MAX_TAG_NAME_LENGTH) {
            push_utf8(&tag_name, c);
        }
        advance(lexer);
    }
    if (tag_name.size > MAX_TAG_NAME_LENGTH) {
        tag_name.size = MAX_TAG_NAME_LENGTH - sizeof(hash);
        for (unsigned i = 0; i < sizeof(hash); i++) {
            array_push(&tag_name, (char)(hash >> (8 * i)));
        }
    }
    return tag_name;
}

// The tag a scanned name stands for; takes ownership of the name.
static Tag tag_for_scanned_name(String name) {
#ifdef HTML_CASE_SENSITIVE_TAGS
    // Only an all-lowercase name is an HTML element; `<Input>` is a component.
    String upper = array_new();
    for (unsigned i = 0; i < name.size; i++) {
        char c = name.contents[i];
        if (c >= 'A' && c <= 'Z') {
            break;
        }
        array_push(&upper, c >= 'a' && c <= 'z' ? (char)(c - 'a' + 'A') : c);
    }
    TagType type = upper.size == name.size ? tag_type_for_name(&upper) : CUSTOM;
    array_delete(&upper);
    Tag tag = tag_new();
    tag.type = type;
    if (type == CUSTOM) {
        tag.custom_tag_name = name;
    } else {
        array_delete(&name);
    }
    return tag;
#else
    return tag_for_name(name);
#endif
}

// A comment ends at `-->` or `--!>`; `<!-->` and `<!--->` are whole comments. As in a browser, one that is never
// closed runs to the end of the file, which also keeps every `<!--` from rescanning it.
static bool scan_comment(TSLexer *lexer) {
    if (lexer->lookahead != '-') {
        return false;
    }
    advance(lexer);
    if (lexer->lookahead != '-') {
        return false;
    }
    advance(lexer);

    lexer->result_symbol = COMMENT;
    unsigned dashes = 2;
    bool bang = false;
    while (!lexer->eof(lexer)) {
        int32_t c = lexer->lookahead;
        advance(lexer);
        if (c == '>' && (dashes >= 2 || bang)) {
            break;
        }
        bang = c == '!' && dashes >= 2;
        dashes = c == '-' ? dashes + 1 : 0;
    }
    lexer->mark_end(lexer);
    return true;
}

// `<![CDATA[ … ]]>` from its `[`. Like a comment, one that is never closed runs to the end of the file.
static bool scan_cdata(TSLexer *lexer) {
    for (const char *c = "[CDATA["; *c; c++) {
        if (lexer->lookahead != *c) {
            return false;
        }
        advance(lexer);
    }

    lexer->result_symbol = CDATA;
    unsigned brackets = 0;
    while (!lexer->eof(lexer)) {
        int32_t c = lexer->lookahead;
        advance(lexer);
        if (c == '>' && brackets >= 2) {
            break;
        }
        brackets = c == ']' ? brackets + 1 : 0;
    }
    lexer->mark_end(lexer);
    return true;
}

// Consumes `name`, given in capitals, and reports whether a tag name ends right after it.
static bool scan_delimiter_name(TSLexer *lexer, const char *name) {
    for (; *name; name++) {
        if ((int32_t)towupper(lexer->lookahead) != *name) {
            return false;
        }
        advance(lexer);
    }
    return lexer->eof(lexer) || iswspace(lexer->lookahead) || lexer->lookahead == '/' || lexer->lookahead == '>';
}

// The content of a script, style or other raw text element. In a script, `<!--` starts the escaped state and a
// `<script` inside that the double escaped state, where `</script` does not close the element.
static bool scan_raw_text(Scanner *scanner, TSLexer *lexer) {
    if (scanner->tags.size == 0) {
        return false;
    }

    TagType type = array_back(&scanner->tags)->type;
    const char *name = type == SCRIPT ? "SCRIPT" : type == STYLE ? "STYLE" : "TEMPLATE";
    enum { DATA_STATE, ESCAPED_STATE, DOUBLE_ESCAPED_STATE } state = DATA_STATE;
    unsigned dashes = 0;

    lexer->result_symbol = RAW_TEXT;
    while (!lexer->eof(lexer)) {
        if (lexer->lookahead == '<') {
            lexer->mark_end(lexer);
            advance(lexer);
            dashes = 0;
            if (lexer->lookahead == '/') {
                advance(lexer);
                if (scan_delimiter_name(lexer, name)) {
                    if (state != DOUBLE_ESCAPED_STATE) {
                        return true;
                    }
                    state = ESCAPED_STATE;
                }
            } else if (type == SCRIPT && state == ESCAPED_STATE) {
                if (scan_delimiter_name(lexer, name)) {
                    state = DOUBLE_ESCAPED_STATE;
                }
            } else if (type == SCRIPT && state == DATA_STATE && lexer->lookahead == '!') {
                advance(lexer);
                if (lexer->lookahead == '-') {
                    advance(lexer);
                    if (lexer->lookahead == '-') {
                        advance(lexer);
                        state = ESCAPED_STATE;
                        dashes = 2;
                    }
                }
            }
            continue;
        }
        if (lexer->lookahead == '>' && dashes >= 2) {
            state = DATA_STATE;
        }
        dashes = lexer->lookahead == '-' ? dashes + 1 : 0;
        advance(lexer);
    }

    lexer->mark_end(lexer);
    return true;
}

// One run of text in `<title>` or `<textarea>`, up to a character reference or the end tag.
static bool scan_rcdata_text(Scanner *scanner, TSLexer *lexer) {
    if (scanner->tags.size == 0) {
        return false;
    }

    const char *name = array_back(&scanner->tags)->type == TITLE ? "TITLE" : "TEXTAREA";
    bool has_text = false;

    lexer->result_symbol = RCDATA_TEXT;
    while (!lexer->eof(lexer)) {
        if (lexer->lookahead == '<') {
            lexer->mark_end(lexer);
            advance(lexer);
            if (lexer->lookahead == '/') {
                advance(lexer);
                if (scan_delimiter_name(lexer, name)) {
                    return has_text;
                }
            }
            has_text = true;
        } else if (lexer->lookahead == '&') {
            lexer->mark_end(lexer);
            advance(lexer);
            if (iswalpha(lexer->lookahead)) {
                return has_text;
            }
            if (lexer->lookahead == '#') {
                advance(lexer);
                if (iswdigit(lexer->lookahead)) {
                    return has_text;
                }
                if (lexer->lookahead == 'x' || lexer->lookahead == 'X') {
                    advance(lexer);
                    if (iswxdigit(lexer->lookahead)) {
                        return has_text;
                    }
                }
            }
            has_text = true;
        } else {
            has_text = has_text || !iswspace(lexer->lookahead);
            advance(lexer);
        }
    }

    lexer->mark_end(lexer);
    return has_text;
}

static void pop_tag(Scanner *scanner) {
    Tag popped_tag = array_pop(&scanner->tags);
    tag_free(&popped_tag);
}

#ifdef HTML_ANY_CASE_END_TAGS
static char fold_case(char c) { return c >= 'a' && c <= 'z' ? (char)(c - 'a' + 'A') : c; }

static bool names_match(const char *a, const char *b, uint32_t size) {
    for (uint32_t i = 0; i < size; i++) {
        if (fold_case(a[i]) != fold_case(b[i])) {
            return false;
        }
    }
    return true;
}
#endif

// Whether a name of an end tag closes an open element. This runs once per open element for a stray end tag, so it
// does not allocate.
static bool end_tag_closes(const Tag *open, const Tag *end) {
#ifdef HTML_ANY_CASE_END_TAGS
    if (open->type != CUSTOM && end->type != CUSTOM) {
        return open->type == end->type;
    }
    if (open->type == CUSTOM && end->type == CUSTOM) {
        return open->custom_tag_name.size == end->custom_tag_name.size &&
               names_match(open->custom_tag_name.contents, end->custom_tag_name.contents, open->custom_tag_name.size);
    }
    const Tag *custom = open->type == CUSTOM ? open : end;
    TagType type = open->type == CUSTOM ? end->type : open->type;
    for (unsigned i = 0; i < sizeof(TAG_TYPES_BY_TAG_NAME) / sizeof(TagMapEntry); i++) {
        const TagMapEntry *entry = &TAG_TYPES_BY_TAG_NAME[i];
        if (entry->tag_type == type && strlen(entry->tag_name) == custom->custom_tag_name.size &&
            names_match(entry->tag_name, custom->custom_tag_name.contents, custom->custom_tag_name.size)) {
            return true;
        }
    }
    return false;
#else
    return tag_eq(open, end);
#endif
}

// Whether the innermost element is a void one whose start tag has ended.
static bool in_void_element(const Scanner *scanner, const bool *valid_symbols) {
    return valid_symbols[IMPLICIT_END_TAG] && !valid_symbols[SELF_CLOSING_TAG_DELIMITER] && scanner->tags.size > 0 &&
           tag_is_void(&scanner->tags.contents[scanner->tags.size - 1]);
}

// Whether the innermost element must end before `next` starts, to keep the stack within its limit.
static bool at_max_depth(const Scanner *scanner, const Tag *next) {
    bool is_end_of_file = next->type == CUSTOM && next->custom_tag_name.size == 0;
    if (scanner->tags.size < MAX_TAG_DEPTH || tag_is_void(next) || is_end_of_file) {
        return false;
    }
    // Astro's fragments and interpolations are entries under names no tag can have; only their closers end them.
    const Tag *parent = array_back(&scanner->tags);
    return parent->type != CUSTOM ||
           (parent->custom_tag_name.contents[0] != '>' && parent->custom_tag_name.contents[0] != '{');
}

// The elements whose end tag HTML lets a page leave out.
static bool tag_has_optional_end(const Tag *tag) {
    switch (tag->type) {
        case BODY:
        case CAPTION:
        case COLGROUP:
        case DD:
        case DT:
        case HEAD:
        case HTML:
        case LI:
        case OPTGROUP:
        case OPTION:
        case P:
        case RB:
        case RP:
        case RT:
        case TBODY:
        case TD:
        case TFOOT:
        case TH:
        case THEAD:
        case TR:
            return true;
        default:
            return false;
    }
}

static bool scan_implicit_end_tag(Scanner *scanner, TSLexer *lexer) {
    Tag *parent = scanner->tags.size == 0 ? NULL : array_back(&scanner->tags);

    bool is_closing_tag = false;
    if (lexer->lookahead == '/') {
        is_closing_tag = true;
        advance(lexer);
    } else {
        if (parent && tag_is_void(parent)) {
            pop_tag(scanner);
            lexer->result_symbol = IMPLICIT_END_TAG;
            return true;
        }
        // A `<` that no letter follows is text.
        if (!iswalpha(lexer->lookahead) && !lexer->eof(lexer)) {
            return false;
        }
    }

    String tag_name = scan_tag_name(lexer);
    if (tag_name.size == 0 && !lexer->eof(lexer)) {
        array_delete(&tag_name);
        return false;
    }

    Tag next_tag = tag_for_scanned_name(tag_name);

    if (is_closing_tag) {
        // The tag correctly closes the topmost element on the stack
        if (scanner->tags.size > 0 && end_tag_closes(array_back(&scanner->tags), &next_tag)) {
            tag_free(&next_tag);
            return false;
        }

        // Otherwise, dig deeper and queue implicit end tags (to be nice in
        // the case of malformed HTML)
        for (unsigned i = scanner->tags.size; i > 0; i--) {
            if (end_tag_closes(&scanner->tags.contents[i - 1], &next_tag)) {
                pop_tag(scanner);
                lexer->result_symbol = IMPLICIT_END_TAG;
                tag_free(&next_tag);
                return true;
            }
        }
    } else if (
        parent &&
        (
            !tag_can_contain(parent, &next_tag) ||
            at_max_depth(scanner, &next_tag) ||
            (tag_has_optional_end(parent) && lexer->eof(lexer))
        )
    ) {
        pop_tag(scanner);
        lexer->result_symbol = IMPLICIT_END_TAG;
        tag_free(&next_tag);
        return true;
    }

    tag_free(&next_tag);
    return false;
}

static TSSymbol html_start_tag_symbol(const Tag *tag, TSLexer *lexer, const bool *valid_symbols);

#ifndef HTML_CUSTOM_START_TAG
static TSSymbol html_start_tag_symbol(const Tag *tag, TSLexer *lexer, const bool *valid_symbols) {
    (void)lexer;
    switch (tag->type) {
        case SCRIPT:
            return SCRIPT_START_TAG_NAME;
        case STYLE:
            return STYLE_START_TAG_NAME;
        case TITLE:
        case TEXTAREA:
            return valid_symbols[RCDATA_START_TAG_NAME] ? RCDATA_START_TAG_NAME : START_TAG_NAME;
        default:
            return START_TAG_NAME;
    }
}
#endif

static bool scan_start_tag_name(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols) {
    String tag_name = scan_tag_name(lexer);
    if (tag_name.size == 0) {
        array_delete(&tag_name);
        return false;
    }

    Tag tag = tag_for_scanned_name(tag_name);
    array_push(&scanner->tags, tag);
    lexer->mark_end(lexer);
    lexer->result_symbol = html_start_tag_symbol(&tag, lexer, valid_symbols);
    return true;
}

static bool scan_end_tag_name(Scanner *scanner, TSLexer *lexer) {
    String tag_name = scan_tag_name(lexer);

    if (tag_name.size == 0) {
        array_delete(&tag_name);
        return false;
    }

    Tag tag = tag_for_scanned_name(tag_name);
    if (scanner->tags.size > 0 && end_tag_closes(array_back(&scanner->tags), &tag)) {
        pop_tag(scanner);
        lexer->result_symbol = END_TAG_NAME;
    } else {
        lexer->result_symbol = ERRONEOUS_END_TAG_NAME;
    }

    tag_free(&tag);
    return true;
}

static bool scan_self_closing_tag_delimiter(Scanner *scanner, TSLexer *lexer) {
    advance(lexer);
    if (lexer->lookahead == '>') {
        advance(lexer);
        if (scanner->tags.size > 0) {
            pop_tag(scanner);
            lexer->result_symbol = SELF_CLOSING_TAG_DELIMITER;
        }
        return true;
    }
    return false;
}

static bool scan(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols) {
    if (valid_symbols[RAW_TEXT] && !valid_symbols[START_TAG_NAME] && !valid_symbols[END_TAG_NAME]) {
        return scan_raw_text(scanner, lexer);
    }

    if (valid_symbols[RCDATA_TEXT] && !valid_symbols[START_TAG_NAME]) {
        return scan_rcdata_text(scanner, lexer);
    }

    // A void element ends right after its start tag, unless its own end tag follows.
    bool is_void = in_void_element(scanner, valid_symbols);
    if (is_void) {
        lexer->mark_end(lexer);
    }

    while (iswspace(lexer->lookahead)) {
        skip(lexer);
    }

    if (is_void && lexer->lookahead != '<' && !lexer->eof(lexer)) {
        pop_tag(scanner);
        lexer->result_symbol = IMPLICIT_END_TAG;
        return true;
    }

    switch (lexer->lookahead) {
        case '<':
            lexer->mark_end(lexer);
            advance(lexer);

            if (lexer->lookahead == '!') {
                if (is_void) {
                    pop_tag(scanner);
                    lexer->result_symbol = IMPLICIT_END_TAG;
                    return true;
                }
                advance(lexer);
                if (lexer->lookahead == '[') {
                    return valid_symbols[CDATA] && scan_cdata(lexer);
                }
                return valid_symbols[COMMENT] && scan_comment(lexer);
            }

            if (valid_symbols[IMPLICIT_END_TAG]) {
                return scan_implicit_end_tag(scanner, lexer);
            }
            break;

        case '\0':
            if (valid_symbols[IMPLICIT_END_TAG]) {
                return scan_implicit_end_tag(scanner, lexer);
            }
            break;

        case '/':
            if (valid_symbols[SELF_CLOSING_TAG_DELIMITER]) {
                return scan_self_closing_tag_delimiter(scanner, lexer);
            }
            break;

        default:
            if ((valid_symbols[START_TAG_NAME] || valid_symbols[END_TAG_NAME]) && !valid_symbols[RAW_TEXT]) {
                return valid_symbols[START_TAG_NAME] ? scan_start_tag_name(scanner, lexer, valid_symbols)
                                                     : scan_end_tag_name(scanner, lexer);
            }
            // An end tag with no element open, where neither of those is expected.
            if (valid_symbols[ERRONEOUS_END_TAG_NAME] && !valid_symbols[RAW_TEXT] && scanner->tags.size == 0) {
                return scan_end_tag_name(scanner, lexer);
            }
    }

    return false;
}

static void destroy(Scanner *scanner) {
    for (unsigned i = 0; i < scanner->tags.size; i++) {
        tag_free(&scanner->tags.contents[i]);
    }
    array_delete(&scanner->tags);
    ts_free(scanner);
}

#ifndef HTML_NO_ENTRY_POINTS
void *tree_sitter_html_external_scanner_create() { return ts_calloc(1, sizeof(Scanner)); }

bool tree_sitter_html_external_scanner_scan(void *payload, TSLexer *lexer, const bool *valid_symbols) {
    return scan((Scanner *)payload, lexer, valid_symbols);
}

unsigned tree_sitter_html_external_scanner_serialize(void *payload, char *buffer) {
    return serialize((Scanner *)payload, buffer);
}

void tree_sitter_html_external_scanner_deserialize(void *payload, const char *buffer, unsigned length) {
    deserialize((Scanner *)payload, buffer, length);
}

void tree_sitter_html_external_scanner_destroy(void *payload) { destroy((Scanner *)payload); }
#endif
