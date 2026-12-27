#include "scanner.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "chars.c"
#include "parser.c"
#include "table.c"
#include "tokens.h"

/// Build a new `RSTScanner` object.
///
/// `destroy_rst_scanner` should be called to safely destroy this object.
static RSTScanner* new_rst_scanner()
{
  RSTScanner* scanner = malloc(sizeof(RSTScanner));
  if (!scanner)
    return NULL;

  scanner->indent_stack = malloc(sizeof(int) * RST_SCANNER_STACK_MAX_CAPACITY);
  if (!scanner->indent_stack) {
    free(scanner);
    return NULL;
  }

  scanner->advance = rst_scanner_advance;
  scanner->skip = rst_scanner_skip;
  scanner->length = 0;
  scanner->options_depth = 0;

  scanner->push = rst_scanner_push;
  scanner->pop = rst_scanner_pop;
  scanner->back = rst_scanner_back;

  scanner->serialize = rst_scanner_serialize;
  scanner->deserialize = rst_scanner_deserialize;
  scanner->scan = rst_scanner_scan;

  return scanner;
}

static void destroy_rst_scanner(RSTScanner* scanner)
{
  free(scanner->indent_stack);
  free(scanner);
}

static void rst_scanner_advance(RSTScanner* scanner)
{
  TSLexer* lexer = scanner->lexer;
  scanner->previous = scanner->lookahead;
  lexer->advance(lexer, false);
  // \r is a visible line terminator (is_newline() is true for it), so
  // tokens end before it and a lone \r -- old-Mac line endings -- still
  // breaks the line. \r\n counts as a single newline: consuming the \r
  // swallows the \n that follows, so no scan ever starts between them.
  if (scanner->previous == CHAR_CARRIAGE_RETURN
      && lexer->lookahead == CHAR_NEWLINE) {
    lexer->advance(lexer, false);
  }
  scanner->lookahead = lexer->lookahead;
  scanner->advanced_chars++;
}

static void rst_scanner_skip(RSTScanner* scanner)
{
  TSLexer* lexer = scanner->lexer;
  scanner->previous = scanner->lookahead;
  lexer->advance(lexer, true);
  // Same \r\n pairing as rst_scanner_advance.
  if (scanner->previous == CHAR_CARRIAGE_RETURN
      && lexer->lookahead == CHAR_NEWLINE) {
    lexer->advance(lexer, true);
  }
  scanner->lookahead = lexer->lookahead;
  // Skipped characters move the token start, so the next advance is
  // again the first character of the token.
  scanner->advanced_chars = 0;
}

static void rst_scanner_push(RSTScanner* scanner, int value)
{
  if (scanner->length >= RST_SCANNER_STACK_MAX_CAPACITY) {
    return;
  }
  scanner->indent_stack[scanner->length++] = value;
}

static int rst_scanner_pop(RSTScanner* scanner)
{
  if (scanner->length <= 0) {
    return 0;
  }
  int value = scanner->indent_stack[--scanner->length];
  // Leaving the directive ends its option list, even without a blank line.
  if (scanner->length < scanner->options_depth) {
    scanner->options_depth = 0;
  }
  return value;
}

static int rst_scanner_back(const RSTScanner* scanner)
{
  if (scanner->length <= 0) {
    return 0;
  }
  return scanner->indent_stack[scanner->length - 1];
}

static unsigned rst_scanner_serialize(RSTScanner* scanner, char* buffer)
{
  // The options depth comes first; the indentation stack follows.
  unsigned offset = sizeof(scanner->options_depth);
  memcpy(buffer, &scanner->options_depth, offset);

  unsigned n = scanner->length;
  unsigned bytes = n * sizeof(int);
  if (offset + bytes > TREE_SITTER_SERIALIZATION_BUFFER_SIZE) {
    n = (TREE_SITTER_SERIALIZATION_BUFFER_SIZE - offset) / sizeof(int);
    bytes = n * sizeof(int);
  }
  memcpy(buffer + offset, scanner->indent_stack, bytes);
  return offset + bytes;
}

static void rst_scanner_deserialize(RSTScanner* scanner, const char* buffer, unsigned length)
{
  scanner->options_depth = 0;
  scanner->length = 0;
  unsigned offset = sizeof(scanner->options_depth);
  if (buffer != NULL && length >= offset) {
    memcpy(&scanner->options_depth, buffer, offset);
    unsigned bytes = length - offset;
    memcpy(scanner->indent_stack, buffer + offset, bytes);
    scanner->length = bytes / sizeof(int);
  }
}

/// Definition-list classifier separator: `` : `` after a term, accepted only
/// when whitespace follows the colon, something follows on the line, and the
/// next line is indented strictly deeper than the current scope --
/// i.e. the line really is a term with a definition under it. Otherwise the
/// span is what docutils reads it as: trailing whitespace before the end of
/// the line, or a colon that is ordinary paragraph text.
static bool rst_scanner_parse_classifier_separator(RSTScanner* scanner)
{
  TSLexer* lexer = scanner->lexer;
  assert(is_inline_space(scanner->lookahead));
  assert(scanner->back(scanner) >= 0);
  // Zero-width end at the start of the whitespace, as parse_indent marks it.
  lexer->mark_end(lexer);
  consume_inline_whitespace(scanner);
  if (is_newline(scanner->lookahead) || scanner->lookahead == CHAR_EOF) {
    return parse_indent_marked(scanner);
  }
  if (scanner->lookahead != ':') {
    // Mid-line whitespace: an extra for the internal lexer.
    return false;
  }
  scanner->advance(scanner);
  lexer->mark_end(lexer);
  bool is_separator = false;
  if (is_inline_space(scanner->lookahead)) {
    consume_inline_whitespace(scanner);
    if (!is_newline(scanner->lookahead)) {
      advance_to_next_line(scanner);
      // A definition starts right after its term. Where only another
      // definition-list item is possible (T_NEWLINE isn't valid), a blank
      // line is still allowed, or the classifier would be lost.
      int indent = scanner->valid_symbols[T_NEWLINE] ? get_indent_level(scanner)
                                                     : skip_blank_lines_get_indent(scanner);
      is_separator = !is_newline(scanner->lookahead) && indent > scanner->back(scanner);
    }
  }
  if (is_separator) {
    lexer->result_symbol = T_CLASSIFIER_SEPARATOR;
    return true;
  }
  // `` : `` is plain text here; a lone ``:`` text token is what the old
  // grammar's fallback produced too.
  return false;
}

static bool rst_scanner_scan(RSTScanner* scanner)
{
  TSLexer* lexer = scanner->lexer;
  const bool* valid_symbols = scanner->valid_symbols;
  int32_t current = lexer->lookahead;

  // Wherever a definition-list term is still possible (the first line of
  // any paragraph or list item), whitespace may start a classifier
  // separator.
  if (valid_symbols[T_CLASSIFIER_SEPARATOR] && !valid_symbols[T_INVALID_TOKEN]
      && is_inline_space(current)) {
    return rst_scanner_parse_classifier_separator(scanner);
  }

  // If all valid symbols are true, tree-sitter is in correction mode,
  // we fallback to parse the content as a text node.
  // TODO: We don't want to parse anything in this case,
  // we should move the text node parsing to JS.
  if (valid_symbols[T_INVALID_TOKEN]) {
    if (!is_space(current) && valid_symbols[T_TEXT]) {
      return parse_text(scanner, true);
    }
    return false;
  }

  if (is_adornment_char(current)
      && (valid_symbols[T_OVERLINE] || valid_symbols[T_TRANSITION])) {
    return parse_overline(scanner);
  }

  // Body-context table intercept. parse_overline runs only when section
  // adornments are valid (top level); inside lists, directives, etc. it
  // doesn't fire and a table border line would otherwise be eaten as a
  // bullet, char_bullet fallback, or text. This branch handles those
  // cases. We commit to the dispatch — once we advance past the leading
  // '+' or '=', the rest of the scanner cannot run, so the dispatcher
  // is responsible for picking the right token (table, char_bullet, or
  // text).
  if (((current == '+' && valid_symbols[T_GRID_TABLE])
          || (current == '=' && valid_symbols[T_SIMPLE_TABLE]))
      && !valid_symbols[T_OVERLINE] && !valid_symbols[T_TRANSITION]) {
    return parse_table_dispatch(scanner);
  }

  if (is_adornment_char(current)
      && (valid_symbols[T_UNDERLINE] || valid_symbols[T_TRANSITION])) {
    return parse_underline(scanner);
  }

  if (is_adornment_char(current) && valid_symbols[T_QUOTED_LITERAL_BLOCK]) {
    return parse_quoted_literal_block(scanner);
  }

  if (current == '.' && valid_symbols[T_EXPLICIT_MARKUP_START]) {
    return parse_explict_markup_start(scanner);
  }

  if (is_attribution_mark(current) && valid_symbols[T_ATTRIBUTION_MARK]) {
    return parse_attribution_mark(scanner);
  }

  if (current == '['
      && (valid_symbols[T_FOOTNOTE_LABEL] || valid_symbols[T_CITATION_LABEL])) {
    return parse_label(scanner);
  }

  if (current == '_' && valid_symbols[T_TARGET_NAME]) {
    return parse_target_name(scanner);
  }

  if (current == '_' && valid_symbols[T_ANONYMOUS_TARGET_MARK]) {
    return parse_anonymous_target_mark(scanner);
  }

  if (current == '|' && valid_symbols[T_SUBSTITUTION_MARK]) {
    return parse_substitution_mark(scanner);
  }

  if (current == '|' && valid_symbols[T_LINE_BLOCK_MARK]) {
    return parse_line_block_mark(scanner);
  }

  if (current == '>' && valid_symbols[T_DOCTEST_BLOCK_MARK]) {
    return parse_doctest_block_mark(scanner);
  }

  if (is_alphanumeric(current) && valid_symbols[T_DIRECTIVE_NAME]) {
    return parse_directive_name(scanner);
  }

  if (valid_symbols[T_REFERENCE_NAME]) {
    return parse_reference_name(scanner);
  }

  if (valid_symbols[T_EMBEDDED_URI] && current != '>'
      && !is_newline(current) && current != '`' && current != CHAR_EOF) {
    return parse_embedded_uri(scanner);
  }

  if (current == '`' && valid_symbols[T_REFERENCE_END_MARK]) {
    return parse_reference_end_mark(scanner);
  }

  // Sub-token dispatch for multi-token inline constructs.
  if (valid_symbols[T_SUBSTITUTION_NAME]) {
    return parse_substitution_name(scanner);
  }
  if (current == '|' && valid_symbols[T_SUBSTITUTION_CLOSE]) {
    return parse_substitution_close(scanner);
  }
  if (valid_symbols[T_INLINE_TARGET_NAME]) {
    return parse_inline_target_name(scanner);
  }
  if (current == '`' && valid_symbols[T_INLINE_TARGET_CLOSE]) {
    return parse_inline_target_close(scanner);
  }
  if (valid_symbols[T_CITATION_REFERENCE_LABEL]) {
    return parse_citation_reference_label(scanner);
  }
  if (valid_symbols[T_FOOTNOTE_REFERENCE_LABEL]) {
    return parse_footnote_reference_label(scanner);
  }
  if (current == ']' && valid_symbols[T_REFERENCE_LABEL_CLOSE]) {
    return parse_reference_label_close(scanner);
  }
  if (valid_symbols[T_INTERPRETED_TEXT_BODY]) {
    return parse_interpreted_text_content(scanner);
  }
  if (current == '_' && valid_symbols[T_REFERENCE_BARE_MARK]) {
    return parse_reference_bare_mark(scanner);
  }

  if (is_inline_markup_start_char(current)
      && (valid_symbols[T_EMPHASIS]
          || valid_symbols[T_STRONG]
          || valid_symbols[T_INTERPRETED_TEXT_OPEN]
          || valid_symbols[T_INTERPRETED_TEXT_PREFIX_OPEN]
          || valid_symbols[T_LITERAL]
          || valid_symbols[T_SUBSTITUTION_OPEN]
          || valid_symbols[T_INLINE_TARGET_OPEN]
          || valid_symbols[T_FOOTNOTE_REFERENCE_OPEN]
          || valid_symbols[T_CITATION_REFERENCE_OPEN]
          || valid_symbols[T_REFERENCE_BARE_NAME]
          || valid_symbols[T_REFERENCE_OPEN_BACKTICK])) {
    return parse_inline_markup(scanner);
  }

  if ((is_numeric_bullet(current) || current == '(')
      && valid_symbols[T_NUMERIC_BULLET]) {
    return parse_numeric_bullet(scanner);
  }

  if (is_char_bullet(current) && valid_symbols[T_CHAR_BULLET]) {
    return parse_char_bullet(scanner);
  }

  if (current == ':' && (valid_symbols[T_LITERAL_INDENTED_BLOCK_MARK] || valid_symbols[T_LITERAL_QUOTED_BLOCK_MARK])) {
    return parse_literal_block_mark(scanner);
  }

  if (current == ':' && (valid_symbols[T_ROLE_NAME_PREFIX] || valid_symbols[T_ROLE_NAME_SUFFIX])) {
    return parse_role(scanner);
  }

  if (current == ':' && valid_symbols[T_FIELD_MARK]) {
    return parse_field_mark(scanner);
  }

  if (current == ':' && valid_symbols[T_FIELD_MARK_END]) {
    return parse_field_mark_end(scanner);
  }

  if (is_abc(current) && valid_symbols[T_STANDALONE_HYPERLINK]) {
    return parse_standalone_hyperlink(scanner);
  }

  if (!is_space(current)
      && !is_internal_reference_char(current)
      && !is_start_char(current)
      && !is_end_char(current)
      && valid_symbols[T_REFERENCE_BARE_NAME]) {
    return parse_reference(scanner);
  }

  if (current == '\\' && valid_symbols[T_ESCAPE_SEQUENCE]) {
    return parse_text(scanner, true);
  }

  if (!is_space(current) && valid_symbols[T_TEXT]) {
    return parse_text(scanner, true);
  }

  if (is_space(current)) {
    return parse_indent(scanner);
  }

  return false;
}
