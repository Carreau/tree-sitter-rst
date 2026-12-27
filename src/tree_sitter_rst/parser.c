#include "parser.h"

#include "chars.h"
#include "table.h"
#include "tokens.h"
#include <stdio.h>

/// Emit ``token_type`` and open a body at the given indentation.
///
/// Past RST_SCANNER_STACK_MAX_CAPACITY nested bodies this emits a token that
/// no rule accepts, so the parser reports an ERROR there. Emitting
/// ``token_type`` without pushing isn't an option: the indentation would still
/// look new to the next scan, and zero-width tokens would repeat forever.
static bool push_indent(RSTScanner* scanner, int indent, enum TokenType token_type)
{
  TSLexer* lexer = scanner->lexer;
  if (scanner->length >= RST_SCANNER_STACK_MAX_CAPACITY) {
    if (token_type == T_INDENT || token_type == T_NEWLINE_INDENT) {
      // These are zero-width, move past the whitespace to make progress.
      lexer->mark_end(lexer);
    }
    lexer->result_symbol = T_INVALID_TOKEN;
    return true;
  }
  scanner->push(scanner, indent);
  lexer->result_symbol = token_type;
  return true;
}

static bool parse_indent(RSTScanner* scanner)
{
  scanner->lexer->mark_end(scanner->lexer);
  return parse_indent_marked(scanner);
}

/// ``parse_indent`` for a caller that already marked the (zero-width) token
/// end at the start of the whitespace run and may have consumed part of it.
static bool parse_indent_marked(RSTScanner* scanner)
{
  const bool* valid_symbols = scanner->valid_symbols;
  TSLexer* lexer = scanner->lexer;

  // Where only T_INDENT is possible, let the internal lexer take the newlines
  // one by one: scanning the whole blank run from each of them is quadratic.
  bool needs_newlines = valid_symbols[T_DEDENT] || valid_symbols[T_BLANKLINE]
      || valid_symbols[T_NEWLINE] || valid_symbols[T_NEWLINE_INDENT];

  int indent = 0;
  int newlines = 0;
  while (true) {
    if (scanner->lookahead == CHAR_SPACE
        || scanner->lookahead == CHAR_VERTICAL_TAB
        || scanner->lookahead == CHAR_FORM_FEED
        || scanner->lookahead == CHAR_NBSP) {
      indent += 1;
    } else if (scanner->lookahead == CHAR_TAB) {
      indent += TAB_STOP;
    } else if (scanner->lookahead == CHAR_EOF) {
      indent = 0;
      newlines++;
      break;
    } else if (scanner->lookahead == CHAR_NEWLINE
        || scanner->lookahead == CHAR_CARRIAGE_RETURN) {
      if (!needs_newlines) {
        return false;
      }
      // A lone \r is a line terminator too; the \n of a \r\n pair is
      // swallowed by skip(), so it is never double-counted here.
      newlines++;
      indent = 0;
    } else {
      break;
    }
    scanner->skip(scanner);
  }

  int current_indent = scanner->back(scanner);
  // T_INDENT is only valid when there are no blank lines preceding the
  // indented content. With blank lines, T_BLANKLINE must be emitted first.
  if (indent > current_indent && valid_symbols[T_INDENT]
      && (newlines == 0 || !valid_symbols[T_BLANKLINE])) {
    return push_indent(scanner, indent, T_INDENT);
  }
  if (newlines) {
    if (indent < current_indent && valid_symbols[T_DEDENT]) {
      scanner->pop(scanner);
      lexer->result_symbol = T_DEDENT;
      return true;
    }

    if ((newlines > 1 || scanner->lookahead == CHAR_EOF) && valid_symbols[T_BLANKLINE]) {
      // A blank line terminates a directive's option list.
      scanner->options_depth = 0;
      lexer->result_symbol = T_BLANKLINE;
      return true;
    }

    if (newlines == 1 && valid_symbols[T_NEWLINE_INDENT] && indent > current_indent) {
      return push_indent(scanner, indent, T_NEWLINE_INDENT);
    }

    if (valid_symbols[T_NEWLINE]) {
      lexer->result_symbol = T_NEWLINE;
      return true;
    }
  }
  return false;
}

static bool parse_overline(RSTScanner* scanner)
{
  const bool* valid_symbols = scanner->valid_symbols;
  TSLexer* lexer = scanner->lexer;
  int32_t adornment = scanner->lookahead;
  uint32_t start_col = lexer->get_column(lexer);

  if (!is_adornment_char(scanner->lookahead)
      || (!valid_symbols[T_OVERLINE] && !valid_symbols[T_TRANSITION])) {
    return false;
  }

  scanner->advance(scanner);
  lexer->mark_end(lexer);
  int overline_length = 1;

  while (true) {
    if (scanner->lookahead != adornment) {
      bool ok = fallback_adornment(scanner, adornment, overline_length);
      if (ok) {
        return true;
      }
      if (is_space(scanner->lookahead)) {
        break;
      }
      // '+' followed by '-'/'='/'+' is the start of a grid-table border
      // — try it before giving up to parse_text.
      if (adornment == '+' && overline_length == 1
          && (scanner->lookahead == '-' || scanner->lookahead == '='
              || scanner->lookahead == '+')) {
        if (try_grid_table_after_plus(scanner, start_col)) {
          return true;
        }
      }
      return parse_text(scanner, false);
    }
    scanner->advance(scanner);
    overline_length++;
  }

  // Mark the transition token
  lexer->mark_end(lexer);

  consume_inline_whitespace(scanner);

  if (!is_newline(scanner->lookahead)) {
    // '=== ===' is a simple-table border, not a section adornment with
    // trailing text. Try the table interpretation before parse_text.
    if (adornment == '=' && scanner->lookahead == '='
        && try_simple_table_after_run(scanner, start_col)) {
      return true;
    }
    return parse_text(scanner, false);
  }

  scanner->advance(scanner);

  bool is_empty = true;
  while (!is_newline(scanner->lookahead)) {
    if (!is_space(scanner->lookahead)) {
      is_empty = false;
    }
    scanner->advance(scanner);
  }

  if (is_empty) {
    // Transitions need to be at least 4 chars long
    if (overline_length >= 4 && valid_symbols[T_TRANSITION]) {
      lexer->result_symbol = T_TRANSITION;
      return true;
    }
    return parse_text(scanner, false);
  }

  scanner->advance(scanner);

  int underline_length = 0;

  while (!is_newline(scanner->lookahead)) {
    if (scanner->lookahead != adornment) {
      if (is_space(scanner->lookahead)) {
        break;
      }
      return parse_text(scanner, false);
    }
    scanner->advance(scanner);
    underline_length++;
  }

  consume_inline_whitespace(scanner);

  if (!is_newline(scanner->lookahead)) {
    return parse_text(scanner, false);
  }

  // The overline_length and the underline_length length must match
  if (overline_length >= 1 && overline_length == underline_length) {
    lexer->result_symbol = T_OVERLINE;
    return true;
  }

  return parse_text(scanner, false);
}

static bool parse_underline(RSTScanner* scanner)
{
  const bool* valid_symbols = scanner->valid_symbols;
  TSLexer* lexer = scanner->lexer;
  int32_t adornment = scanner->lookahead;

  if (!is_adornment_char(scanner->lookahead)
      || (!valid_symbols[T_UNDERLINE] && !valid_symbols[T_TRANSITION])) {
    return false;
  }

  scanner->advance(scanner);
  lexer->mark_end(lexer);
  int underline_length = 1;

  while (!is_newline(scanner->lookahead)) {
    if (scanner->lookahead != adornment) {
      bool ok = fallback_adornment(scanner, adornment, underline_length);
      if (ok) {
        return true;
      }
      if (is_space(scanner->lookahead)) {
        break;
      }
      return parse_text(scanner, false);
    }
    scanner->advance(scanner);
    underline_length++;
  }

  // Mark the transition token
  lexer->mark_end(lexer);

  consume_inline_whitespace(scanner);

  if (!is_newline(scanner->lookahead)) {
    return parse_text(scanner, false);
  }

  // ``::`` on its own line is the literal-block marker, not a section
  // underline. The spec requires the underline to be at least as long as
  // the title text, and a two-character ``::`` is much more often a literal
  // block marker than a one- or two-letter title's adornment. Hand the token
  // off to ``parse_inner_literal_block_mark`` if the parser is willing to
  // accept it. Without this check ``parse_underline`` greedily consumes the
  // ``::`` and the indented block that follows is parsed as a block_quote
  // (#27).
  // Transitions need to be at least 4 chars long
  if (underline_length >= 4 && valid_symbols[T_TRANSITION]) {
    lexer->result_symbol = T_TRANSITION;
    return true;
  }

  // ``::`` on its own line is the literal-block marker, not a section
  // underline. The spec requires the underline to be at least as long as the
  // title text, and ``::`` only matches a one- or two-character title --
  // which essentially never appears in real documents, while the literal
  // block reading is everywhere. Refuse the underline so the parser doesn't
  // commit the preceding line to a title (#27). The subsequent indented
  // block still ends up inside the paragraph rather than a literal_block,
  // but that's a downstream limitation -- the structural fix here is what
  // unblocks correct section nesting.
  if (adornment == ':' && underline_length == 2) {
    return false;
  }

  if (underline_length >= 1 && valid_symbols[T_UNDERLINE]) {
    lexer->result_symbol = T_UNDERLINE;
    return true;
  }

  return parse_text(scanner, false);
}

/// If the adnorment is not valid, try to parse a different token.
///
/// Lots of adornments are also valid tokens, so we need to check for each one of them.
static bool fallback_adornment(RSTScanner* scanner, int32_t adornment, int adornment_length)
{
  const bool* valid_symbols = scanner->valid_symbols;
  TSLexer* lexer = scanner->lexer;

  // ``\`` is an adornment char too, but a single one escapes the next char.
  if (adornment == '\\' && adornment_length == 1 && valid_symbols[T_ESCAPE_SEQUENCE]
      && !is_newline(scanner->lookahead)) {
    scanner->advance(scanner);
    lexer->mark_end(lexer);
    lexer->result_symbol = T_ESCAPE_SEQUENCE;
    return true;
  }

  if (adornment_length == 1) {
    if (is_space(scanner->lookahead)) {
      if (is_char_bullet(adornment) && valid_symbols[T_CHAR_BULLET]) {
        bool ok = parse_inner_list_element(scanner, 1, T_CHAR_BULLET);
        if (ok) {
          return true;
        }
      } else if (adornment == '|' && valid_symbols[T_LINE_BLOCK_MARK]) {
        bool ok = parse_inner_list_element(scanner, 1, T_LINE_BLOCK_MARK);
        if (ok) {
          return true;
        }
      }
    } else {
      if (adornment == '*' && valid_symbols[T_EMPHASIS]) {
        return parse_inner_inline_markup(scanner, IM_EMPHASIS);
      }
      if (adornment == ':' && (valid_symbols[T_ROLE_NAME_PREFIX] || valid_symbols[T_ROLE_NAME_SUFFIX])) {
        bool ok = parse_inner_role(scanner);
        if (ok) {
          return true;
        }
        return parse_text(scanner, false);
      }
      if (adornment == ':' && valid_symbols[T_FIELD_MARK]) {
        bool ok = parse_inner_field_mark(scanner);
        if (ok) {
          return true;
        }
        return parse_text(scanner, false);
      }
      if (adornment == '`' && (valid_symbols[T_INTERPRETED_TEXT_OPEN] || valid_symbols[T_INTERPRETED_TEXT_PREFIX_OPEN])) {
        return parse_inner_inline_markup(scanner, IM_INTERPRETED_TEXT | IM_INTERPRETED_TEXT_PREFIX);
      }
      if (adornment == '|' && valid_symbols[T_SUBSTITUTION_OPEN]) {
        return parse_substitution_open_inner(scanner);
      }
      if (adornment == '_' && scanner->lookahead == '`' && valid_symbols[T_INLINE_TARGET_OPEN]) {
        scanner->advance(scanner); // consume '`'
        scanner->lexer->mark_end(scanner->lexer);
        return parse_inline_target_open_inner(scanner);
      }
      if (adornment == '[' && (valid_symbols[T_FOOTNOTE_REFERENCE_OPEN] || valid_symbols[T_CITATION_REFERENCE_OPEN])) {
        return parse_label_open_inner(scanner);
      }
      if (adornment == '#'
          && (scanner->lookahead == '.' || scanner->lookahead == ')')) {
        scanner->advance(scanner);
        bool ok = parse_inner_list_element(scanner, 2, T_NUMERIC_BULLET);
        if (ok) {
          return true;
        }
      }
      if (adornment == '(' && is_numeric_bullet(scanner->lookahead) && valid_symbols[T_NUMERIC_BULLET]) {
        return parse_inner_numeric_bullet(scanner, true);
      }
    }
  } else if (adornment_length >= 2) {
    if (is_space(scanner->lookahead)) {
      if (adornment_length == 3
          && adornment == '>'
          && valid_symbols[T_DOCTEST_BLOCK_MARK]) {
        lexer->mark_end(lexer);
        lexer->result_symbol = T_DOCTEST_BLOCK_MARK;
        return true;
      }
      if (adornment_length == 2 && adornment == '.') {
        return parse_inner_list_element(scanner, 2, T_EXPLICIT_MARKUP_START);
      }
      if (adornment_length == 2
          && adornment == '_'
          && valid_symbols[T_ANONYMOUS_TARGET_MARK]) {
        lexer->mark_end(lexer);
        lexer->result_symbol = T_ANONYMOUS_TARGET_MARK;
        return true;
      }
      if (adornment_length == 2
          && adornment == ':'
          && (valid_symbols[T_LITERAL_INDENTED_BLOCK_MARK] || valid_symbols[T_LITERAL_QUOTED_BLOCK_MARK])) {
        return parse_inner_literal_block_mark(scanner);
      }
    } else {
      if (adornment == '*' && valid_symbols[T_STRONG]) {
        return parse_inner_inline_markup(scanner, IM_STRONG);
      }
      if (adornment == '`' && valid_symbols[T_LITERAL]) {
        return parse_inner_inline_markup(scanner, IM_LITERAL);
      }
      if (adornment == '|' && valid_symbols[T_SUBSTITUTION_OPEN]) {
        return parse_substitution_open_inner(scanner);
      }
      if (adornment == '[' && (valid_symbols[T_FOOTNOTE_REFERENCE_OPEN] || valid_symbols[T_CITATION_REFERENCE_OPEN])) {
        return parse_label_open_inner(scanner);
      }
    }
  }
  return false;
}

static bool parse_char_bullet(RSTScanner* scanner)
{
  const bool* valid_symbols = scanner->valid_symbols;

  if (!is_char_bullet(scanner->lookahead) || !valid_symbols[T_CHAR_BULLET]) {
    return false;
  }

  scanner->advance(scanner);
  bool ok = parse_inner_list_element(scanner, 1, T_CHAR_BULLET);
  if (ok) {
    return true;
  }

  return parse_text(scanner, true);
}

static bool parse_numeric_bullet(RSTScanner* scanner)
{
  const bool* valid_symbols = scanner->valid_symbols;

  if (!valid_symbols[T_NUMERIC_BULLET]) {
    return false;
  }

  bool parenthesized = false;
  if (scanner->lookahead == '(') {
    scanner->advance(scanner);
    parenthesized = true;
  }

  if (is_numeric_bullet(scanner->lookahead)) {
    return parse_inner_numeric_bullet(scanner, parenthesized);
  }

  return false;
}

static bool parse_inner_numeric_bullet(RSTScanner* scanner, bool parenthesized)
{
  const bool* valid_symbols = scanner->valid_symbols;
  TSLexer* lexer = scanner->lexer;

  if (!is_numeric_bullet(scanner->lookahead) || !valid_symbols[T_NUMERIC_BULLET]) {
    return false;
  }

  scanner->advance(scanner);
  int consumed_chars = 1;

  if (is_numeric_bullet_simple(scanner->previous)) {
    while (is_numeric_bullet_simple(scanner->lookahead) && scanner->lookahead != '#') {
      scanner->advance(scanner);
      consumed_chars++;
    }
  } else if (is_numeric_bullet_abc_lower(scanner->previous)) {
    if (is_numeric_bullet_roman_lower(scanner->previous)) {
      while (is_numeric_bullet_roman_lower(scanner->lookahead)) {
        scanner->advance(scanner);
        consumed_chars++;
      }
    }
  } else if (is_numeric_bullet_abc_upper(scanner->previous)) {
    if (is_numeric_bullet_roman_upper(scanner->previous)) {
      while (is_numeric_bullet_roman_upper(scanner->lookahead)) {
        scanner->advance(scanner);
        consumed_chars++;
      }
    }
  } else {
    return false;
  }

  if ((parenthesized && scanner->lookahead == ')')
      || (!parenthesized && (scanner->lookahead == '.' || scanner->lookahead == ')'))) {
    scanner->advance(scanner);
    consumed_chars++;
    consumed_chars += parenthesized ? 1 : 0;
    bool ok = parse_inner_list_element(scanner, consumed_chars, T_NUMERIC_BULLET);
    if (ok) {
      return true;
    }
  } else {
    if (is_abc(scanner->lookahead) && valid_symbols[T_STANDALONE_HYPERLINK]) {
      return parse_inner_standalone_hyperlink(scanner);
    }
    if (is_alphanumeric(scanner->lookahead) && valid_symbols[T_REFERENCE_BARE_NAME]) {
      return parse_reference(scanner);
    }
    if (is_internal_reference_char(scanner->lookahead) && valid_symbols[T_REFERENCE_BARE_NAME]) {
      lexer->mark_end(lexer);
      return parse_inner_reference(scanner);
    }
    return parse_text(scanner, true);
  }
  return parse_text(scanner, true);
}

static bool parse_explict_markup_start(RSTScanner* scanner)
{
  const bool* valid_symbols = scanner->valid_symbols;

  if (scanner->lookahead != '.' || !valid_symbols[T_EXPLICIT_MARKUP_START]) {
    return false;
  }

  scanner->advance(scanner);

  if (scanner->lookahead != '.') {
    return false;
  }

  scanner->advance(scanner);

  bool ok = parse_inner_list_element(scanner, 2, T_EXPLICIT_MARKUP_START);
  if (ok) {
    return true;
  }

  return false;
}

static bool parse_inner_list_element(RSTScanner* scanner, int consumed_chars, enum TokenType token_type)
{
  const bool* valid_symbols = scanner->valid_symbols;
  TSLexer* lexer = scanner->lexer;

  if (!valid_symbols[token_type]) {
    return false;
  }

  if (is_space(scanner->lookahead)) {
    lexer->mark_end(lexer);
    lexer->result_symbol = token_type;

    // Set indent level to the first non-whitespace char
    int indent = scanner->back(scanner) + consumed_chars + get_indent_level(scanner);

    // If it's an empty line and T_EXPLICIT_MARKUP_START, then it's an empty comment.
    // Empty comments don't consume any following indented text.
    if (is_newline(scanner->lookahead) && token_type == T_EXPLICIT_MARKUP_START) {
      bool is_empty = true;
      scanner->advance(scanner);
      while (!is_newline(scanner->lookahead)) {
        if (!is_space(scanner->lookahead)) {
          is_empty = false;
          break;
        }
        scanner->advance(scanner);
      }
      if (is_empty && valid_symbols[T_EMPTY_COMMENT]) {
        lexer->result_symbol = T_EMPTY_COMMENT;
        return true;
      }
    } else if (token_type == T_EXPLICIT_MARKUP_START) {
      int stop_indent = scanner->back(scanner);
      // Footnotes, citations and targets hold regular body elements (or a
      // link), so only the first line sets their indentation.
      bool is_label = scanner->lookahead == '[' || scanner->lookahead == '_';
      advance_to_next_line(scanner);

      // The body of a directive or comment lives at the smallest indentation
      // of the lines below the marker. Usually that's the first one, but
      // arguments can continue on a deeper line, and content can start with
      // a deeper block.
      indent = is_label ? skip_blank_lines_get_indent(scanner)
                        : min_indent_in_block(scanner, stop_indent);
      if (indent <= stop_indent) {
        indent = stop_indent + 1;
      }
    } else if (token_type == T_NUMERIC_BULLET) {
      // Check if the next line is an underline.
      // In that case, the list item is just a normal text from a title,
      // the underline must be at least as long as the title
      // https://github.com/stsewd/tree-sitter-rst/issues/30.

      // Go to the next line.
      consumed_chars = indent;
      while (!is_newline(scanner->lookahead)) {
        consumed_chars++;
        scanner->advance(scanner);
      }
      scanner->advance(scanner);

      // Check if that line is a valid underline.
      int32_t adornment = scanner->lookahead;
      int adornment_length = 0;
      if (is_adornment_char(adornment)) {
        while (true) {
          if (is_newline(scanner->lookahead)) {
            break;
          }
          if (scanner->lookahead != adornment) {
            adornment_length = -1;
            break;
          }
          adornment_length++;
          scanner->advance(scanner);
        }
      }
      if (adornment_length > 0 && adornment_length >= consumed_chars) {
        return parse_text(scanner, false);
      }
    }

    return push_indent(scanner, indent, token_type);
  }

  return false;
}

static bool parse_field_mark(RSTScanner* scanner)
{
  const bool* valid_symbols = scanner->valid_symbols;
  TSLexer* lexer = scanner->lexer;

  if (scanner->lookahead != ':' || !valid_symbols[T_FIELD_MARK]) {
    return false;
  }

  scanner->advance(scanner);
  lexer->mark_end(lexer);

  if (is_space(scanner->lookahead)) {
    return parse_text(scanner, true);
  }

  bool ok = parse_inner_field_mark(scanner);
  if (ok) {
    return true;
  }
  return parse_text(scanner, false);
}

static bool parse_inner_field_mark(RSTScanner* scanner)
{
  const bool* valid_symbols = scanner->valid_symbols;
  TSLexer* lexer = scanner->lexer;

  if (!valid_symbols[T_FIELD_MARK]) {
    return false;
  }

  if (scanner->lookahead == ':' && scanner->advanced_chars == 1) {
    return false; // ``::`` isn't an empty field name.
  }

  bool is_escaped = false;
  while (!is_newline(scanner->lookahead)) {
    // A backslash escapes the following character, so an escaped colon
    // (``:a\: b:``) does not terminate the field name.
    if (scanner->lookahead == '\\') {
      scanner->advance(scanner);
      is_escaped = true;
      if (is_newline(scanner->lookahead)) {
        return false; // The name can't continue on the next line.
      }
    } else {
      is_escaped = false;
    }

    if (scanner->lookahead == ':' && !is_space(scanner->previous) && !is_escaped) {
      scanner->advance(scanner);
      if (is_space(scanner->lookahead)) {
        break;
      }
      if (scanner->lookahead == '`') {
        return false; // An interpreted text with a role.
      }
    }

    scanner->advance(scanner);
  }

  if (scanner->previous == ':' && is_space(scanner->lookahead)) {
    lexer->result_symbol = T_FIELD_MARK;
    return true;
  }
  return false;
}

/// Decide the indentation level to push for a field body, given the
/// indentation of the first non-blank line after the field marker.
///
/// ``empty_marker`` is true when the marker has no value on its own line
/// (e.g. ``:nowrap:``) and ``immediate_blank`` is true when a blank line
/// separates the marker from that first non-blank line.
///
/// A directive's option list ends at the first blank line, so a value-less
/// option followed by a blank line must NOT absorb the indented block that
/// follows -- that block is the directive's content. We push an indent one
/// deeper than the content so the field body resolves to empty: the content
/// dedents straight back out and is reparsed as the directive content block.
/// Outside of directive options the historical behaviour is kept: the field
/// body adopts the following indented block (across blank lines if needed).
static int field_body_indent(RSTScanner* scanner, int indent, bool empty_marker,
    bool immediate_blank)
{
  int back = scanner->back(scanner);
  if (scanner->options_depth > 0 && scanner->length == scanner->options_depth
      && empty_marker && immediate_blank
      && indent > back) {
    return indent + 1;
  }
  if (indent > back) {
    return indent;
  }
  return back + 1;
}

static bool parse_field_mark_end(RSTScanner* scanner)
{
  const bool* valid_symbols = scanner->valid_symbols;
  TSLexer* lexer = scanner->lexer;

  if (scanner->lookahead != ':' || !valid_symbols[T_FIELD_MARK_END]) {
    return false;
  }

  scanner->advance(scanner);
  lexer->mark_end(lexer);

  if (is_space(scanner->lookahead)) {
    // A marker with no value on its own line ends in a newline (or EOF).
    bool empty_marker = is_newline(scanner->lookahead) || scanner->lookahead == CHAR_EOF;
    // Consume all whitespaces.
    get_indent_level(scanner);
    advance_to_next_line(scanner);

    // The first non-empty line after the field name marker determines the
    // indentation of the field body. Whether that line is separated from the
    // marker by a blank line matters for directive options (see helper).
    bool immediate_blank = is_newline(scanner->lookahead) || scanner->lookahead == CHAR_EOF;
    int indent = skip_blank_lines_get_indent(scanner);

    indent = field_body_indent(scanner, indent, empty_marker, immediate_blank);
    return push_indent(scanner, indent, T_FIELD_MARK_END);
  }

  return parse_text(scanner, false);
}

static bool parse_label(RSTScanner* scanner)
{
  const bool* valid_symbols = scanner->valid_symbols;
  TSLexer* lexer = scanner->lexer;

  if (scanner->lookahead != '['
      || !(valid_symbols[T_FOOTNOTE_LABEL] || valid_symbols[T_CITATION_LABEL])) {
    return false;
  }
  scanner->advance(scanner);
  unsigned type = parse_inner_label_name(scanner);
  if ((type == IM_CITATION_REFERENCE && valid_symbols[T_CITATION_LABEL])
      || (type == IM_FOOTNOTE_REFERENCE && valid_symbols[T_FOOTNOTE_LABEL])) {
    scanner->advance(scanner);
    if (is_space(scanner->lookahead)) {
      lexer->mark_end(lexer);
      if (type == IM_CITATION_REFERENCE) {
        lexer->result_symbol = T_CITATION_LABEL;
      } else if (type == IM_FOOTNOTE_REFERENCE) {
        lexer->result_symbol = T_FOOTNOTE_LABEL;
      }
      return true;
    }
  }

  return false;
}

static unsigned parse_inner_label_name(RSTScanner* scanner)
{
  unsigned type = IM_NONE;
  if (is_number(scanner->lookahead)) {
    while (is_number(scanner->lookahead)) {
      scanner->advance(scanner);
    }
    if (scanner->lookahead == ']') {
      type = IM_FOOTNOTE_REFERENCE;
    } else {
      if (parse_inner_alphanumeric_label(scanner)) {
        type = IM_CITATION_REFERENCE;
      }
    }
  } else if (scanner->lookahead == '*') {
    type = IM_FOOTNOTE_REFERENCE;
    scanner->advance(scanner);
  } else if (scanner->lookahead == '#') {
    scanner->advance(scanner);
    if (scanner->lookahead == ']') {
      type = IM_FOOTNOTE_REFERENCE;
    } else if (is_alphanumeric(scanner->lookahead)) {
      if (parse_inner_alphanumeric_label(scanner)) {
        type = IM_FOOTNOTE_REFERENCE;
      }
    }
  } else if (is_alphanumeric(scanner->lookahead)) {
    if (parse_inner_alphanumeric_label(scanner)) {
      type = IM_CITATION_REFERENCE;
    }
  } else {
    return IM_NONE;
  }

  if (scanner->lookahead == ']') {
    return type;
  }

  return IM_NONE;
}

static bool parse_inner_alphanumeric_label(RSTScanner* scanner)
{
  if (!(is_alphanumeric(scanner->lookahead)
          || is_internal_reference_char(scanner->lookahead))) {
    return false;
  }

  bool internal_symbol = false;
  while (is_alphanumeric(scanner->lookahead) || is_internal_reference_char(scanner->lookahead)) {
    if (is_internal_reference_char(scanner->lookahead)) {
      if (internal_symbol) {
        return false;
      }
      internal_symbol = true;
    } else {
      internal_symbol = false;
    }
    scanner->advance(scanner);
  }

  if (scanner->lookahead == ']') {
    return true;
  }

  return false;
}

static bool parse_target_name(RSTScanner* scanner)
{
  const bool* valid_symbols = scanner->valid_symbols;
  TSLexer* lexer = scanner->lexer;

  if (scanner->lookahead != '_' || !valid_symbols[T_TARGET_NAME]) {
    return false;
  }

  scanner->advance(scanner);

  if (scanner->lookahead == '_') {
    scanner->advance(scanner);
  } else if (scanner->lookahead == '`') {
    // Find ending "`:".
    while (true) {
      if (scanner->lookahead == '`') {
        scanner->advance(scanner);
        if (scanner->lookahead == ':') {
          break;
        }
      }

      if (is_newline(scanner->lookahead)) {
        break;
      }

      scanner->advance(scanner);
    }
  } else {
    bool is_escaped = false;
    while (true) {
      if (scanner->lookahead == '\\') {
        scanner->advance(scanner);
        is_escaped = true;
      } else {
        is_escaped = false;
      }

      if (is_newline(scanner->lookahead)) {
        break;
      }

      if (scanner->lookahead == ':' && !is_escaped) {
        break;
      }
      scanner->advance(scanner);
    }
  }

  // check for ': '
  if (scanner->lookahead != ':') {
    return false;
  }

  scanner->advance(scanner);

  if (is_space(scanner->lookahead)) {
    lexer->mark_end(lexer);
    lexer->result_symbol = T_TARGET_NAME;
    return true;
  }

  return false;
}

static bool parse_anonymous_target_mark(RSTScanner* scanner)
{
  const bool* valid_symbols = scanner->valid_symbols;
  TSLexer* lexer = scanner->lexer;

  if (scanner->lookahead != '_' || !valid_symbols[T_ANONYMOUS_TARGET_MARK]) {
    return false;
  }

  scanner->advance(scanner);

  // The first thing in a nested body can also be an inline target.
  if (scanner->lookahead == '`' && valid_symbols[T_INLINE_TARGET_OPEN]) {
    scanner->advance(scanner);
    lexer->mark_end(lexer);
    return parse_inline_target_open_inner(scanner) || parse_text(scanner, false);
  }
  if (scanner->lookahead != '_') {
    return false;
  }

  scanner->advance(scanner);

  if (is_space(scanner->lookahead)) {
    lexer->mark_end(lexer);
    lexer->result_symbol = T_ANONYMOUS_TARGET_MARK;
    return true;
  }

  return false;
}

static bool parse_directive_name(RSTScanner* scanner)
{
  const bool* valid_symbols = scanner->valid_symbols;
  TSLexer* lexer = scanner->lexer;

  if (!is_alphanumeric(scanner->lookahead) || !valid_symbols[T_DIRECTIVE_NAME]) {
    return false;
  }

  scanner->advance(scanner);

  bool internal_symbol = false;
  bool keep_parsing = true;
  while (is_alphanumeric(scanner->lookahead)
      || is_internal_reference_char(scanner->lookahead)
      || is_inline_space(scanner->lookahead)) {
    // Directive names can have one (and only one) space before `::`.
    if (is_inline_space(scanner->lookahead)) {
      lexer->mark_end(lexer);
      scanner->advance(scanner);
      scanner->advance(scanner);
      keep_parsing = false;
      break;
    }
    if (is_internal_reference_char(scanner->lookahead)) {
      if (internal_symbol) {
        break;
      }
      internal_symbol = true;
      lexer->mark_end(lexer);
    } else {
      internal_symbol = false;
    }
    scanner->advance(scanner);
  }

  if (scanner->lookahead != ':' || scanner->previous != ':') {
    return parse_text(scanner, keep_parsing);
  }
  scanner->advance(scanner);

  if (is_space(scanner->lookahead)) {
    // The directive's option field list (if any) starts right after the
    // name. Mark that we're in option context so a value-less option
    // followed by a blank line ends the list instead of swallowing the
    // directive content. This ends at the first blank line, or when the
    // directive itself is closed (see rst_scanner_pop).
    scanner->options_depth = scanner->length;
    lexer->result_symbol = T_DIRECTIVE_NAME;
    return true;
  }

  return false;
}

static bool parse_substitution_mark(RSTScanner* scanner)
{
  const bool* valid_symbols = scanner->valid_symbols;
  TSLexer* lexer = scanner->lexer;

  if (scanner->lookahead != '|' || !valid_symbols[T_SUBSTITUTION_MARK]) {
    return false;
  }

  scanner->advance(scanner);

  if (!is_space(scanner->lookahead)) {
    // Scan forward to find a closing '|' that is immediately followed by
    // inline whitespace.  The substitution name may itself contain '|' (e.g.
    // |bio|hazard|), so we skip any '|' whose next character is not inline
    // space and keep looking for the real close.
    int consumed = 0;
    while (scanner->lookahead != CHAR_EOF && !is_newline(scanner->lookahead)) {
      if (scanner->lookahead == '|') {
        if (consumed > 0 && !is_space(scanner->previous)) {
          // Peek at the char after this '|'.
          scanner->advance(scanner); // consume '|'
          if (is_inline_space(scanner->lookahead)) {
            lexer->mark_end(lexer);
            lexer->result_symbol = T_SUBSTITUTION_MARK;
            return true;
          }
          // Not inline space after '|' — embedded '|' in the name; continue.
          consumed++;
          continue;
        }
        return false;
      }
      // A backslash escapes the following character, so an escaped '|' is
      // part of the name.
      if (scanner->lookahead == '\\') {
        scanner->advance(scanner);
        consumed++;
        if (is_newline(scanner->lookahead)) {
          return false;
        }
      }
      scanner->advance(scanner);
      consumed++;
    }
  }
  return false;
}

static bool parse_literal_block_mark(RSTScanner* scanner)
{
  const bool* valid_symbols = scanner->valid_symbols;

  if (scanner->lookahead != ':'
      || !(valid_symbols[T_LITERAL_INDENTED_BLOCK_MARK] || valid_symbols[T_LITERAL_QUOTED_BLOCK_MARK])) {
    return false;
  }

  scanner->advance(scanner);

  if (scanner->lookahead != ':') {
    if (valid_symbols[T_ROLE_NAME_PREFIX] || valid_symbols[T_ROLE_NAME_SUFFIX]) {
      return parse_inner_role(scanner);
    }
    return false;
  }

  scanner->lexer->mark_end(scanner->lexer);
  scanner->advance(scanner);
  if (scanner->lookahead == ':') {
    // More than two colons: only the last two can be the mark.
    return parse_text(scanner, false);
  }

  return parse_inner_literal_block_mark(scanner);
}

/// A ``::`` that ends a paragraph line but has no literal block after it
/// (docutils: "Literal block expected; none found") stays in the paragraph
/// as text. The token end was already marked right after the ``::``.
/// Returning false here instead would hand the span to the internal lexer,
/// whose merged lex states can match the directive ``::`` token and turn
/// the whole paragraph into an ERROR.
static bool literal_block_mark_as_text(RSTScanner* scanner)
{
  if (!scanner->valid_symbols[T_TEXT]) {
    return false;
  }
  scanner->lexer->result_symbol = T_TEXT;
  return true;
}

static bool parse_inner_literal_block_mark(RSTScanner* scanner)
{
  const bool* valid_symbols = scanner->valid_symbols;
  TSLexer* lexer = scanner->lexer;

  if (!(valid_symbols[T_LITERAL_INDENTED_BLOCK_MARK] || valid_symbols[T_LITERAL_QUOTED_BLOCK_MARK])) {
    return false;
  }

  lexer->mark_end(lexer);

  if (!is_space(scanner->lookahead)) {
    // ``::`` inside a word (``module.py::Class``).
    return literal_block_mark_as_text(scanner);
  }

  consume_inline_whitespace(scanner);

  if (!is_newline(scanner->lookahead)) {
    return parse_text(scanner, false);
  }

  scanner->advance(scanner);

  // Make sure there is blank line
  while (!is_newline(scanner->lookahead)) {
    if (!is_space(scanner->lookahead)) {
      return literal_block_mark_as_text(scanner);
    }
    scanner->advance(scanner);
  }
  scanner->advance(scanner);

  // Skip all whitespaces and newlines and
  // get the indentation level of the first non-empty line.
  int indent = -1;
  while (scanner->lookahead != CHAR_EOF) {
    int local_indent = get_indent_level(scanner);
    if (!is_newline(scanner->lookahead)) {
      indent = local_indent;
      break;
    }
    scanner->advance(scanner);
  }

  // Literal blocks need to be indented, and quoted literal blocks
  // need to start with an adornment at the same indentation level.
  if (indent > scanner->back(scanner)) {
    if (!valid_symbols[T_LITERAL_INDENTED_BLOCK_MARK]) {
      return false;
    }
    return push_indent(scanner, scanner->back(scanner) + 1, T_LITERAL_INDENTED_BLOCK_MARK);
  }
  if (indent == scanner->back(scanner) && is_adornment_char(scanner->lookahead)) {
    lexer->result_symbol = T_LITERAL_QUOTED_BLOCK_MARK;
    return valid_symbols[T_LITERAL_QUOTED_BLOCK_MARK];
  }
  return literal_block_mark_as_text(scanner);
}

static bool parse_quoted_literal_block(RSTScanner* scanner)
{
  const bool* valid_symbols = scanner->valid_symbols;
  TSLexer* lexer = scanner->lexer;

  if (!is_adornment_char(scanner->lookahead) || !valid_symbols[T_QUOTED_LITERAL_BLOCK]) {
    return false;
  }

  int32_t adornment = scanner->lookahead;
  int current_indent = scanner->back(scanner);

  while (true) {
    while (!is_newline(scanner->lookahead)) {
      scanner->advance(scanner);
    }
    lexer->mark_end(lexer);

    scanner->advance(scanner);

    // Check if it's an empty line or if the indentation was broken.
    int indent = get_indent_level(scanner);
    if (indent != current_indent || scanner->lookahead != adornment) {
      break;
    }
  }
  lexer->result_symbol = T_QUOTED_LITERAL_BLOCK;
  return true;
}

static bool parse_line_block_mark(RSTScanner* scanner)
{
  const bool* valid_symbols = scanner->valid_symbols;

  if (scanner->lookahead != '|' || !valid_symbols[T_LINE_BLOCK_MARK]) {
    return false;
  }

  scanner->advance(scanner);

  if (is_space(scanner->lookahead)) {
    return parse_inner_list_element(scanner, 1, T_LINE_BLOCK_MARK);
  }

  // The first thing in a nested body can also be a substitution reference.
  scanner->lexer->mark_end(scanner->lexer);
  return parse_substitution_open_inner(scanner) || parse_text(scanner, false);
}

static bool parse_attribution_mark(RSTScanner* scanner)
{
  const bool* valid_symbols = scanner->valid_symbols;

  if (!is_attribution_mark(scanner->lookahead) || !valid_symbols[T_ATTRIBUTION_MARK]) {
    return false;
  }

  int consumed_chars = 0;
  if (scanner->lookahead == '-') {
    while (scanner->lookahead == '-') {
      consumed_chars++;
      scanner->advance(scanner);
    }

    if (consumed_chars < 2 || consumed_chars > 3) {
      // A single dash followed by a space is a char bullet, not an attribution.
      // parse_char_bullet can't be tried after this point because we've already
      // advanced past the dash, so handle the fallback here.
      if (consumed_chars == 1 && is_space(scanner->lookahead) && valid_symbols[T_CHAR_BULLET]) {
        return parse_inner_list_element(scanner, 1, T_CHAR_BULLET);
      }
      return false;
    }
  } else {
    scanner->advance(scanner);
    consumed_chars++;
  }

  return parse_inner_list_element(scanner, consumed_chars, T_ATTRIBUTION_MARK);
}

static bool parse_doctest_block_mark(RSTScanner* scanner)
{
  const bool* valid_symbols = scanner->valid_symbols;
  TSLexer* lexer = scanner->lexer;

  if (scanner->lookahead != '>' || !valid_symbols[T_DOCTEST_BLOCK_MARK]) {
    return false;
  }

  int consumed_chars = 0;
  while (scanner->lookahead == '>') {
    consumed_chars++;
    scanner->advance(scanner);
  }

  if (consumed_chars == 3 && is_space(scanner->lookahead)) {
    lexer->mark_end(lexer);
    lexer->result_symbol = T_DOCTEST_BLOCK_MARK;
    return true;
  }
  // Not a doctest block mark (requires exactly '>>> ').  Fall back to text so
  // that a bare '>' or '>>' inside a body element (e.g. a bullet list item
  // like "- >0 : not converged") does not produce an ERROR node.
  return parse_text(scanner, true);
}

static bool parse_inline_markup(RSTScanner* scanner)
{
  const bool* valid_symbols = scanner->valid_symbols;
  TSLexer* lexer = scanner->lexer;
  scanner->advance(scanner);
  lexer->mark_end(lexer);

  unsigned type = 0;

  if (scanner->previous == '*' && scanner->lookahead == '*' && valid_symbols[T_STRONG]) {
    type = IM_STRONG;
  } else if (scanner->previous == '*' && valid_symbols[T_EMPHASIS]) {
    type = IM_EMPHASIS;
  } else if (scanner->previous == '`' && scanner->lookahead == '`' && valid_symbols[T_LITERAL]) {
    type = IM_LITERAL;
  } else if (scanner->previous == '`' && (valid_symbols[T_INTERPRETED_TEXT_OPEN] || valid_symbols[T_INTERPRETED_TEXT_PREFIX_OPEN])) {
    type = IM_INTERPRETED_TEXT | IM_INTERPRETED_TEXT_PREFIX;
  } else if (scanner->previous == '|' && valid_symbols[T_SUBSTITUTION_OPEN]) {
    return parse_substitution_open_inner(scanner);
  } else if (scanner->previous == '_' && scanner->lookahead == '`' && valid_symbols[T_INLINE_TARGET_OPEN]) {
    scanner->advance(scanner); // consume '`'
    lexer->mark_end(lexer); // mark_end after '_`'
    return parse_inline_target_open_inner(scanner);
  } else if (scanner->previous == '[' && (valid_symbols[T_FOOTNOTE_REFERENCE_OPEN] || valid_symbols[T_CITATION_REFERENCE_OPEN])) {
    return parse_label_open_inner(scanner);
  }

  // Skip one char for tokens that start with a double char
  if (type & (IM_STRONG | IM_LITERAL)) {
    scanner->advance(scanner);
  }

  // The next character can't be a white space
  if (is_space(scanner->lookahead)) {
    if (type & IM_EMPHASIS) {
      bool ok = parse_inner_list_element(scanner, 1, T_CHAR_BULLET);
      if (ok) {
        return true;
      }
    }
    if (valid_symbols[T_TEXT]) {
      lexer->mark_end(lexer);
      lexer->result_symbol = T_TEXT;
      return true;
    }
    return false;
  }

  return parse_inner_inline_markup(scanner, type);
}

static bool parse_inner_inline_markup(RSTScanner* scanner, unsigned type)
{
  const bool* valid_symbols = scanner->valid_symbols;
  TSLexer* lexer = scanner->lexer;

  int consumed_chars = 0;
  bool word_found = false;
  bool is_escaped = false;

  // Interpreted text and backticked references emit just their opening
  // backtick here; this scan only checks that there is a valid close. Skip the
  // word-boundary mark_end calls so the after-first-backtick mark_end (set by
  // the caller) is preserved.
  bool open_only = type & (IM_INTERPRETED_TEXT | IM_INTERPRETED_TEXT_PREFIX);

  while (scanner->lookahead != CHAR_EOF) {
    // Skip indentation
    if (is_newline(scanner->lookahead)) {
      if (!word_found) {
        word_found = true;
        if (!open_only) {
          lexer->mark_end(lexer);
        }
      }
      scanner->advance(scanner);
      int indent = get_indent_level(scanner);
      if (indent != scanner->back(scanner) || is_newline(scanner->lookahead)) {
        break;
      }
    }

    // Skip escaped chars, literals don't have them
    if (scanner->lookahead == '\\' && !(type & IM_LITERAL)) {
      is_escaped = true;
      scanner->advance(scanner);
      if (is_newline(scanner->lookahead)) {
        break;
      }
    } else {
      is_escaped = false;
    }

    // Mark the end of the word if a space was found
    if (!word_found && is_space(scanner->lookahead)) {
      word_found = true;
      if (!open_only) {
        lexer->mark_end(lexer);
      }
    }

    // Mark the end of the word if a start char was found
    if (!word_found && is_start_char(scanner->lookahead)) {
      word_found = true;
      if (!open_only) {
        lexer->mark_end(lexer);
      }
    }

    // Check if it's a terminal character
    if (consumed_chars > 0 && !is_space(scanner->previous) && is_inline_markup_end_char(scanner->lookahead)
        // Literal is the only inline markup that doesn't care if the previous
        // char is '\'
        && (!is_escaped || (type & IM_LITERAL))) {
      scanner->advance(scanner);

      bool is_valid = true;
      bool advance = false;

      if ((type & IM_STRONG) && scanner->previous == '*' && scanner->lookahead == '*') {
        lexer->result_symbol = T_STRONG;
        while (scanner->lookahead == '*') {
          scanner->advance(scanner);
          consumed_chars++;
        }
      } else if ((type & IM_EMPHASIS) && scanner->previous == '*') {
        lexer->result_symbol = T_EMPHASIS;
      } else if ((type & IM_LITERAL) && scanner->previous == '`' && scanner->lookahead == '`') {
        lexer->result_symbol = T_LITERAL;
        while (scanner->lookahead == '`') {
          scanner->advance(scanner);
          consumed_chars++;
        }
      } else if ((type & IM_INTERPRETED_TEXT || type & IM_INTERPRETED_TEXT_PREFIX) && scanner->previous == '`') {
        // `\`text\`_` / `\`text\`__` -- emit just the opening backtick as
        // T_REFERENCE_OPEN_BACKTICK so the name / URI / end mark can be
        // separated by subsequent scanner calls.
        if (scanner->lookahead == '_' && valid_symbols[T_REFERENCE_OPEN_BACKTICK]) {
          scanner->advance(scanner);
          if (scanner->lookahead == '_') {
            scanner->advance(scanner);
          }
          if (is_space(scanner->lookahead) || is_end_char(scanner->lookahead)) {
            lexer->result_symbol = T_REFERENCE_OPEN_BACKTICK;
            return true;
          }
          consumed_chars++;
          continue;
        }
        if (is_space(scanner->lookahead) || is_end_char(scanner->lookahead)) {
          // The role, if any, follows the text (`text`:role:).
          bool has_role = false;
          if (scanner->lookahead == ':' && valid_symbols[T_INTERPRETED_TEXT_PREFIX_OPEN]) {
            scanner->advance(scanner);
            has_role = parse_role_name(scanner);
          }
          lexer->result_symbol = has_role ? T_INTERPRETED_TEXT_PREFIX_OPEN : T_INTERPRETED_TEXT_OPEN;
          return true;
        }
        is_valid = false;
      } else {
        is_valid = false;
      }

      if (advance) {
        scanner->advance(scanner);
        consumed_chars++;
      }

      // The next char should be a whitespace or an end char
      if (is_valid && (is_space(scanner->lookahead) || is_end_char(scanner->lookahead))) {
        lexer->mark_end(lexer);
        return true;
      }
    } else {
      scanner->advance(scanner);
    }

    consumed_chars++;
  }

  if (!word_found && is_newline(scanner->lookahead)) {
    return parse_text(scanner, true);
  }
  return parse_text(scanner, false);
}

// ---------------------------------------------------------------------------
// interpreted_text sub-tokens
// ---------------------------------------------------------------------------

// Whether the backtick that was just consumed closes interpreted text or an
// inline target. The caller checks that it isn't escaped or preceded by a
// whitespace. For interpreted text, this must accept the same close that
// parse_inner_inline_markup found.
static bool is_backtick_close(RSTScanner* scanner)
{
  return is_space(scanner->lookahead) || is_end_char(scanner->lookahead);
}

// Emits the next token inside interpreted text: T_INTERPRETED_TEXT_BODY,
// T_ESCAPE_SEQUENCE or T_INTERPRETED_TEXT_CLOSE. The opening token is only
// emitted when there is a valid close, so there is no need to validate the
// content again.
static bool parse_interpreted_text_content(RSTScanner* scanner)
{
  const bool* valid_symbols = scanner->valid_symbols;
  TSLexer* lexer = scanner->lexer;
  // The scan for the close may have left a stale lookahead.
  scanner->lookahead = lexer->lookahead;

  // A backtick can only be here after an escape sequence.
  if (scanner->lookahead == '`') {
    scanner->advance(scanner);
    if (is_backtick_close(scanner) && valid_symbols[T_INTERPRETED_TEXT_CLOSE]) {
      lexer->mark_end(lexer);
      lexer->result_symbol = T_INTERPRETED_TEXT_CLOSE;
      return true;
    }
  } else if (scanner->lookahead == '\\') {
    scanner->advance(scanner);
    if (is_newline(scanner->lookahead) || scanner->lookahead == CHAR_EOF) {
      return false;
    }
    scanner->advance(scanner);
    // A backtick after an escaped whitespace doesn't close the text. The next
    // scan can't see that whitespace, so keep them together as text.
    if (!is_space(scanner->previous) || scanner->lookahead != '`') {
      if (!valid_symbols[T_ESCAPE_SEQUENCE]) {
        return false;
      }
      lexer->mark_end(lexer);
      lexer->result_symbol = T_ESCAPE_SEQUENCE;
      return true;
    }
  }

  while (scanner->lookahead != CHAR_EOF) {
    if (is_newline(scanner->lookahead)) {
      scanner->advance(scanner);
      int indent = get_indent_level(scanner);
      if (indent != scanner->back(scanner) || is_newline(scanner->lookahead)) {
        return false;
      }
      continue;
    }
    if (scanner->lookahead == '\\') {
      lexer->mark_end(lexer);
      lexer->result_symbol = T_INTERPRETED_TEXT_BODY;
      return true;
    }
    if (scanner->lookahead == '`' && !is_space(scanner->previous)) {
      lexer->mark_end(lexer);
      scanner->advance(scanner);
      if (is_backtick_close(scanner)) {
        lexer->result_symbol = T_INTERPRETED_TEXT_BODY;
        return true;
      }
      continue;
    }
    scanner->advance(scanner);
  }
  return false;
}

// ---------------------------------------------------------------------------
// substitution_reference sub-tokens
// ---------------------------------------------------------------------------

// Consumes a '|' and the optional '_' / '__' after it (|name|_ or |name|__),
// and checks if they close a substitution reference. Like any other inline
// markup, the close must be followed by a whitespace or an end char.
static bool consume_substitution_close(RSTScanner* scanner)
{
  scanner->advance(scanner); // consume '|'
  for (int i = 0; i < 2 && scanner->lookahead == '_'; i++) {
    scanner->advance(scanner);
  }
  return is_space(scanner->lookahead) || is_end_char(scanner->lookahead)
      || scanner->lookahead == CHAR_EOF;
}

// Called after '|' is already consumed and mark_end is set to after '|'.
// Speculatively scans to verify a valid close '|' exists, then returns
// T_SUBSTITUTION_OPEN with the span covering only the opening '|'.
// The function speculatively scans forward to verify a valid close '|'
// exists, but the token boundary was already set by the caller (via
// mark_end after consuming '|'), so the speculative advances do not
// extend the token.
//
// IMPORTANT: When this function returns false, it restores
// scanner->lookahead and scanner->previous to their pre-scan values.
// This is necessary because the function is also called from
// fallback_adornment (inside parse_overline/parse_underline), and
// those callers inspect scanner->lookahead after the call returns.  If
// we leave scanner->lookahead at the end of the speculative scan (e.g.
// at '\n'), the is_space() guards in parse_underline will fire
// incorrectly and emit a spurious T_UNDERLINE token.
static bool parse_substitution_open_inner(RSTScanner* scanner)
{
  TSLexer* lexer = scanner->lexer;
  if (!scanner->valid_symbols[T_SUBSTITUTION_OPEN]) {
    return false;
  }
  if (is_space(scanner->lookahead)) {
    return false; // substitution content can't start with whitespace
  }
  // Save scanner-level state so we can restore on failure.
  int32_t saved_lookahead = scanner->lookahead;
  int32_t saved_previous = scanner->previous;
  // Speculatively scan for a valid closing '|'.
  int consumed = 0;
  bool is_escaped = false;
  while (scanner->lookahead != CHAR_EOF) {
    if (is_newline(scanner->lookahead)) {
      scanner->advance(scanner);
      int indent = get_indent_level(scanner);
      if (indent != scanner->back(scanner) || is_newline(scanner->lookahead)) {
        scanner->lookahead = saved_lookahead;
        scanner->previous = saved_previous;
        return false;
      }
      is_escaped = false;
      continue;
    }
    if (!is_escaped && scanner->lookahead == '|' && consumed > 0 && !is_space(scanner->previous)) {
      if (consume_substitution_close(scanner)) {
        lexer->result_symbol = T_SUBSTITUTION_OPEN;
        return true;
      }
      // Not a close (e.g. the second '|' in |a|b|), it's part of the name.
      continue;
    }
    if (scanner->lookahead == '\\') {
      is_escaped = !is_escaped;
    } else {
      is_escaped = false;
    }
    scanner->advance(scanner);
    consumed++;
  }
  scanner->lookahead = saved_lookahead;
  scanner->previous = saved_previous;
  return false;
}

// Reads the substitution name (the text between the pipes).  Called after
// T_SUBSTITUTION_OPEN: scanner is positioned at the first name character.
static bool parse_substitution_name(RSTScanner* scanner)
{
  TSLexer* lexer = scanner->lexer;
  if (!scanner->valid_symbols[T_SUBSTITUTION_NAME]) {
    return false;
  }
  // Sync scanner->lookahead: the preceding speculative scan in
  // parse_substitution_open_inner may have left scanner->lookahead stale.
  scanner->lookahead = lexer->lookahead;
  // This must find the same close as parse_substitution_open_inner.
  int consumed = 0;
  bool is_escaped = false;
  while (scanner->lookahead != CHAR_EOF) {
    if (is_newline(scanner->lookahead)) {
      scanner->advance(scanner);
      int indent = get_indent_level(scanner);
      if (indent != scanner->back(scanner) || is_newline(scanner->lookahead)) {
        return false;
      }
      is_escaped = false;
      continue;
    }
    if (!is_escaped && scanner->lookahead == '|' && consumed > 0 && !is_space(scanner->previous)) {
      lexer->mark_end(lexer);
      if (consume_substitution_close(scanner)) {
        lexer->result_symbol = T_SUBSTITUTION_NAME;
        return true;
      }
      continue;
    }
    if (scanner->lookahead == '\\') {
      is_escaped = !is_escaped;
    } else {
      is_escaped = false;
    }
    scanner->advance(scanner);
    consumed++;
  }
  return false;
}

// Reads the closing '|' and any trailing '_' or '__' (hyperlink suffix).
static bool parse_substitution_close(RSTScanner* scanner)
{
  TSLexer* lexer = scanner->lexer;
  // Sync stale scanner->lookahead from the actual lexer position.
  scanner->lookahead = lexer->lookahead;
  if (scanner->lookahead != '|' || !scanner->valid_symbols[T_SUBSTITUTION_CLOSE]) {
    return false;
  }
  if (consume_substitution_close(scanner)) {
    lexer->mark_end(lexer);
    lexer->result_symbol = T_SUBSTITUTION_CLOSE;
    return true;
  }
  return false;
}

// ---------------------------------------------------------------------------
// inline_target sub-tokens
// ---------------------------------------------------------------------------

// Called after '_`' is already consumed and mark_end is set to after '_`'.
// Speculatively verifies a valid closing '`' exists, then returns
// T_INLINE_TARGET_OPEN.
// Saves and restores scanner->lookahead/previous on failure for the same
// reason as parse_substitution_open_inner (see its comment).
static bool parse_inline_target_open_inner(RSTScanner* scanner)
{
  TSLexer* lexer = scanner->lexer;
  if (!scanner->valid_symbols[T_INLINE_TARGET_OPEN]) {
    return false;
  }
  if (is_space(scanner->lookahead)) {
    return false;
  }
  int32_t saved_lookahead = scanner->lookahead;
  int32_t saved_previous = scanner->previous;
  // Speculatively scan for the closing backtick.
  bool is_escaped = false;
  int consumed = 0;
  while (scanner->lookahead != CHAR_EOF) {
    if (is_newline(scanner->lookahead)) {
      scanner->advance(scanner);
      int indent = get_indent_level(scanner);
      if (indent != scanner->back(scanner) || is_newline(scanner->lookahead)) {
        scanner->lookahead = saved_lookahead;
        scanner->previous = saved_previous;
        return false;
      }
      is_escaped = false;
      continue;
    }
    if (!is_escaped && scanner->lookahead == '`' && consumed > 0 && !is_space(scanner->previous)) {
      scanner->advance(scanner);
      if (is_backtick_close(scanner)) {
        lexer->result_symbol = T_INLINE_TARGET_OPEN;
        return true;
      }
      continue;
    }
    if (scanner->lookahead == '\\') {
      is_escaped = !is_escaped;
    } else {
      is_escaped = false;
    }
    scanner->advance(scanner);
    consumed++;
  }
  scanner->lookahead = saved_lookahead;
  scanner->previous = saved_previous;
  return false;
}

// Reads the inline target name between '_`' and '`'.
static bool parse_inline_target_name(RSTScanner* scanner)
{
  TSLexer* lexer = scanner->lexer;
  if (!scanner->valid_symbols[T_INLINE_TARGET_NAME]) {
    return false;
  }
  // Sync stale scanner->lookahead from the actual lexer position.
  scanner->lookahead = lexer->lookahead;
  int consumed = 0;
  bool is_escaped = false;
  while (scanner->lookahead != CHAR_EOF) {
    if (is_newline(scanner->lookahead)) {
      scanner->advance(scanner);
      int indent = get_indent_level(scanner);
      if (indent != scanner->back(scanner) || is_newline(scanner->lookahead)) {
        return false;
      }
      is_escaped = false;
      continue;
    }
    if (!is_escaped && scanner->lookahead == '`' && consumed > 0 && !is_space(scanner->previous)) {
      lexer->mark_end(lexer);
      scanner->advance(scanner);
      if (is_backtick_close(scanner)) {
        lexer->result_symbol = T_INLINE_TARGET_NAME;
        return true;
      }
      continue;
    }
    if (scanner->lookahead == '\\') {
      is_escaped = !is_escaped;
    } else {
      is_escaped = false;
    }
    scanner->advance(scanner);
    consumed++;
  }
  return false;
}

// Reads the closing backtick of an inline target.
static bool parse_inline_target_close(RSTScanner* scanner)
{
  TSLexer* lexer = scanner->lexer;
  // Sync stale scanner->lookahead from the actual lexer position.
  scanner->lookahead = lexer->lookahead;
  if (scanner->lookahead != '`' || !scanner->valid_symbols[T_INLINE_TARGET_CLOSE]) {
    return false;
  }
  scanner->advance(scanner); // consume '`'
  lexer->mark_end(lexer);
  lexer->result_symbol = T_INLINE_TARGET_CLOSE;
  return true;
}

// ---------------------------------------------------------------------------
// citation_reference and footnote_reference sub-tokens
// ---------------------------------------------------------------------------

// Called after '[' is already consumed and mark_end is set to after '['.
// Reads ahead to classify the content and verify the ']_' close, then emits
// either T_CITATION_REFERENCE_OPEN or T_FOOTNOTE_REFERENCE_OPEN.
static bool parse_label_open_inner(RSTScanner* scanner)
{
  TSLexer* lexer = scanner->lexer;
  bool want_citation = scanner->valid_symbols[T_CITATION_REFERENCE_OPEN];
  bool want_footnote = scanner->valid_symbols[T_FOOTNOTE_REFERENCE_OPEN];
  if (!want_citation && !want_footnote) {
    return false;
  }
  // parse_inner_label_name advances through the label content and leaves
  // scanner->lookahead at ']' if successful.
  unsigned type = parse_inner_label_name(scanner);
  if (type == IM_NONE) {
    return parse_text(scanner, false);
  }
  // Verify the closing ']_'.
  if (scanner->lookahead != ']') {
    return parse_text(scanner, false);
  }
  scanner->advance(scanner); // past ']'
  if (scanner->lookahead != '_') {
    return parse_text(scanner, false);
  }
  scanner->advance(scanner); // past '_'
  if (!is_space(scanner->lookahead) && !is_end_char(scanner->lookahead)) {
    return parse_text(scanner, false);
  }
  if (type == IM_CITATION_REFERENCE && want_citation) {
    lexer->result_symbol = T_CITATION_REFERENCE_OPEN;
    return true;
  }
  if (type == IM_FOOTNOTE_REFERENCE && want_footnote) {
    lexer->result_symbol = T_FOOTNOTE_REFERENCE_OPEN;
    return true;
  }
  return false;
}

// Reads the citation label text (alphanumeric, no brackets).
static bool parse_citation_reference_label(RSTScanner* scanner)
{
  TSLexer* lexer = scanner->lexer;
  if (!scanner->valid_symbols[T_CITATION_REFERENCE_LABEL]) {
    return false;
  }
  // Sync stale scanner->lookahead from the actual lexer position.
  scanner->lookahead = lexer->lookahead;
  bool ok = parse_inner_alphanumeric_label(scanner);
  if (!ok || scanner->lookahead != ']') {
    return false;
  }
  lexer->mark_end(lexer); // mark before ']'
  lexer->result_symbol = T_CITATION_REFERENCE_LABEL;
  return true;
}

// Reads the footnote label text: digits, '#', '#name', or '*'.
static bool parse_footnote_reference_label(RSTScanner* scanner)
{
  TSLexer* lexer = scanner->lexer;
  if (!scanner->valid_symbols[T_FOOTNOTE_REFERENCE_LABEL]) {
    return false;
  }
  // Sync stale scanner->lookahead from the actual lexer position.
  scanner->lookahead = lexer->lookahead;
  if (scanner->lookahead == '*') {
    scanner->advance(scanner);
    if (scanner->lookahead != ']') {
      return false;
    }
    lexer->mark_end(lexer);
    lexer->result_symbol = T_FOOTNOTE_REFERENCE_LABEL;
    return true;
  }
  if (scanner->lookahead == '#') {
    scanner->advance(scanner);
    if (scanner->lookahead == ']') {
      lexer->mark_end(lexer);
      lexer->result_symbol = T_FOOTNOTE_REFERENCE_LABEL;
      return true;
    }
    if (is_alphanumeric(scanner->lookahead)) {
      bool ok = parse_inner_alphanumeric_label(scanner);
      if (!ok || scanner->lookahead != ']') {
        return false;
      }
      lexer->mark_end(lexer);
      lexer->result_symbol = T_FOOTNOTE_REFERENCE_LABEL;
      return true;
    }
    return false;
  }
  if (is_number(scanner->lookahead)) {
    while (is_number(scanner->lookahead)) {
      scanner->advance(scanner);
    }
    if (scanner->lookahead != ']') {
      return false;
    }
    lexer->mark_end(lexer);
    lexer->result_symbol = T_FOOTNOTE_REFERENCE_LABEL;
    return true;
  }
  return false;
}

// Reads the shared ']_' close for both citation and footnote references.
static bool parse_reference_label_close(RSTScanner* scanner)
{
  TSLexer* lexer = scanner->lexer;
  // Sync stale scanner->lookahead from the actual lexer position.
  scanner->lookahead = lexer->lookahead;
  if (scanner->lookahead != ']'
      || (!scanner->valid_symbols[T_REFERENCE_LABEL_CLOSE])) {
    return false;
  }
  scanner->advance(scanner); // consume ']'
  if (scanner->lookahead != '_') {
    return false;
  }
  scanner->advance(scanner); // consume '_'
  lexer->mark_end(lexer);
  lexer->result_symbol = T_REFERENCE_LABEL_CLOSE;
  return true;
}

// ---------------------------------------------------------------------------
// bare reference sub-tokens
// ---------------------------------------------------------------------------

// Emits T_REFERENCE_BARE_NAME: the alphanumeric portion of a bare reference,
// stopping just before the trailing '_' or '__'.  mark_end is set to the
// position right before the first character of the trailing mark, so that
// tree-sitter rewinds there for the next T_REFERENCE_BARE_MARK call.
//
// Strategy: every time we advance past a '_' that could be an internal
// separator, we first call mark_end (capturing everything up to but not
// including that '_').  If we later verify the trailing mark pattern, the
// last such mark_end is the correct name boundary.
static bool parse_reference_bare_name(RSTScanner* scanner)
{
  TSLexer* lexer = scanner->lexer;
  if (!scanner->valid_symbols[T_REFERENCE_BARE_NAME]) {
    return false;
  }
  // Sync scanner->lookahead with the authoritative lexer position; this
  // function may be called from the top-level scan dispatch before any
  // scanner->advance has been issued in this scan round.
  scanner->lookahead = lexer->lookahead;
  if (is_space(scanner->lookahead) || is_internal_reference_char(scanner->lookahead)
      || is_start_char(scanner->lookahead) || is_end_char(scanner->lookahead)) {
    return false;
  }

  scanner->advance(scanner); // consume first alphanumeric char
  bool internal_symbol = is_internal_reference_char(scanner->previous);
  bool is_word = false;

  while ((!is_space(scanner->lookahead) && !is_end_char(scanner->lookahead))
      || is_internal_reference_char(scanner->lookahead)) {
    if (scanner->lookahead == CHAR_EOF) {
      break;
    }
    if (internal_symbol && is_internal_reference_char(scanner->lookahead)
        && scanner->previous == '_' && scanner->lookahead != '_') {
      break; // ``name_:`` -- keep the end marked before the ``_``.
    }
    if (is_start_char(scanner->lookahead) && !is_word) {
      is_word = true;
      // If this isn't a reference, the text ends here, so that the next scan
      // starts at this char (e.g. the ``::`` in ``Example 1::``).
      lexer->mark_end(lexer);
    }
    if (is_internal_reference_char(scanner->lookahead)) {
      if (internal_symbol) {
        break; // two consecutive internal chars
      }
      internal_symbol = true;
      if (scanner->lookahead == '_') {
        // This '_' could be the trailing mark; record the name boundary.
        lexer->mark_end(lexer);
      }
    } else {
      internal_symbol = false;
    }
    scanner->advance(scanner);
  }

  // Handle anonymous references: two consecutive '_' exit the loop above via
  // the "two consecutive internal chars" break.  Advance past the second '_'.
  if (scanner->lookahead == '_' && scanner->previous == '_') {
    scanner->advance(scanner);
  }

  // Must end with '_' followed by whitespace or end punctuation.
  if (scanner->previous != '_'
      || (!is_space(scanner->lookahead) && !is_end_char(scanner->lookahead))) {
    return parse_text(scanner, !is_word);
  }

  // mark_end was set just before the trailing '_' (or the first '_' of '__').
  lexer->result_symbol = T_REFERENCE_BARE_NAME;
  return true;
}

// Emits T_REFERENCE_BARE_MARK: '_' or '__'.
static bool parse_reference_bare_mark(RSTScanner* scanner)
{
  TSLexer* lexer = scanner->lexer;
  // Sync scanner->lookahead; may be stale if called from top-level dispatch.
  scanner->lookahead = lexer->lookahead;
  if (scanner->lookahead != '_' || !scanner->valid_symbols[T_REFERENCE_BARE_MARK]) {
    return false;
  }
  scanner->advance(scanner); // consume first '_'
  if (scanner->lookahead == '_') {
    scanner->advance(scanner); // consume second '_' for anonymous
  }
  if (is_space(scanner->lookahead) || is_end_char(scanner->lookahead)) {
    lexer->mark_end(lexer);
    lexer->result_symbol = T_REFERENCE_BARE_MARK;
    return true;
  }
  return false;
}

// parse_reference is kept as a thin dispatcher used by parse_inner_numeric_bullet
// and parse_inner_standalone_hyperlink.  When T_REFERENCE_BARE_NAME is in
// valid_symbols the grammar is already on the bare-reference path; when it is
// not, fall back to text so the caller can degrade gracefully.
static bool parse_reference(RSTScanner* scanner)
{
  return parse_reference_bare_name(scanner);
}

// parse_inner_reference is still called by parse_inner_standalone_hyperlink
// after the scheme has been consumed.  It replaces the old monolithic path with
// the new bare-name scan.
static bool parse_inner_reference(RSTScanner* scanner)
{
  TSLexer* lexer = scanner->lexer;

  // The caller has already advanced one char; replicate the internal-symbol
  // state as the old function did.
  bool internal_symbol = is_internal_reference_char(scanner->previous);
  bool is_word = false;
  while ((!is_space(scanner->lookahead) && !is_end_char(scanner->lookahead))
      || is_internal_reference_char(scanner->lookahead)) {
    if (scanner->lookahead == CHAR_EOF) {
      break;
    }
    if (internal_symbol && is_internal_reference_char(scanner->lookahead)
        && scanner->previous == '_' && scanner->lookahead != '_') {
      break; // ``name_:`` -- keep the end marked before the ``_``.
    }
    if (is_start_char(scanner->lookahead) && !is_word) {
      is_word = true;
      lexer->mark_end(lexer);
    }
    if (is_internal_reference_char(scanner->lookahead)) {
      if (internal_symbol) {
        break;
      }
      internal_symbol = true;
      if (scanner->lookahead == '_') {
        lexer->mark_end(lexer);
      }
    } else {
      internal_symbol = false;
    }
    scanner->advance(scanner);
  }

  // Handle anonymous '__'.
  if (scanner->lookahead == '_' && scanner->previous == '_') {
    scanner->advance(scanner);
  }

  if (scanner->previous == '_'
      && (is_space(scanner->lookahead) || is_end_char(scanner->lookahead))) {
    // mark_end was set in the loop before consuming '_', so the name token
    // stops before the trailing mark. Do NOT call mark_end here.
    lexer->result_symbol = T_REFERENCE_BARE_NAME;
    return true;
  }

  return parse_text(scanner, !is_word);
}

// Emit the visible-name portion of a backticked reference. Stops before any
// trailing whitespace that introduces an embedded `<URI>`, before the
// closing `\`` of a phrase reference, or returns false for the empty-text
// embedded form (where the lexer is already at `<`).
static bool parse_reference_name(RSTScanner* scanner)
{
  TSLexer* lexer = scanner->lexer;
  const bool* valid_symbols = scanner->valid_symbols;

  if (!valid_symbols[T_REFERENCE_NAME]) {
    return false;
  }

  // Empty link text (`\`<uri>\`__`) or unexpected close: leave for the
  // literal `<` / T_REFERENCE_END_MARK paths.
  if (scanner->lookahead == '<' || scanner->lookahead == '`'
      || is_space(scanner->lookahead)) {
    return false;
  }

  bool is_escaped = false;
  int consumed = 0;

  while (scanner->lookahead != CHAR_EOF) {
    // Track candidate end at every non-space-to-whitespace transition so the
    // trailing separator before `<URI>` (or before the closing `\``) is not
    // included in the name.
    if (consumed > 0
        && is_space(scanner->lookahead)
        && !is_space(scanner->previous)) {
      lexer->mark_end(lexer);
    }

    if (is_newline(scanner->lookahead)) {
      scanner->advance(scanner);
      int indent = get_indent_level(scanner);
      if (indent != scanner->back(scanner) || is_newline(scanner->lookahead)) {
        return false;
      }
      continue;
    }

    if (scanner->lookahead == '\\' && !is_escaped) {
      is_escaped = true;
      scanner->advance(scanner);
      consumed++;
      continue;
    }

    // Candidate embedded URI: `<` after whitespace. Look ahead for the
    // matching `>` followed by `\`_` / `\`__` -- only then is this an
    // embedded URI and the name ends here. Otherwise `<` is part of the
    // name and we keep scanning past it.
    if (!is_escaped && scanner->lookahead == '<' && is_space(scanner->previous)) {
      scanner->advance(scanner);
      consumed++;
      while (scanner->lookahead != '>' && scanner->lookahead != '`'
          && !is_newline(scanner->lookahead) && scanner->lookahead != CHAR_EOF) {
        scanner->advance(scanner);
        consumed++;
      }
      if (scanner->lookahead == '>') {
        scanner->advance(scanner);
        consumed++;
        if (scanner->lookahead == '`') {
          scanner->advance(scanner);
          if (scanner->lookahead == '_') {
            lexer->result_symbol = T_REFERENCE_NAME;
            return true;
          }
        }
      }
      // Not an embedded URI; continue scanning -- mark_end will be updated
      // by subsequent transitions or by the phrase close below.
      is_escaped = false;
      continue;
    }

    // Phrase close: stop right at the closing `\``.
    if (!is_escaped && scanner->lookahead == '`' && !is_space(scanner->previous)) {
      lexer->mark_end(lexer);
      lexer->result_symbol = T_REFERENCE_NAME;
      return true;
    }

    is_escaped = false;
    scanner->advance(scanner);
    consumed++;
  }

  return false;
}

// Emit the URI content of an embedded URI reference, without the surrounding
// angle brackets. The grammar matches `<` and `>` as literal tokens, so this
// is invoked only when the lexer is positioned just after `<`, and stops
// short of `>` (mark_end before consuming it).
static bool parse_embedded_uri(RSTScanner* scanner)
{
  TSLexer* lexer = scanner->lexer;

  if (!scanner->valid_symbols[T_EMBEDDED_URI]) {
    return false;
  }

  while (scanner->lookahead != '>'
      && !is_newline(scanner->lookahead)
      && scanner->lookahead != '`'
      && scanner->lookahead != CHAR_EOF) {
    scanner->advance(scanner);
  }

  if (scanner->lookahead != '>') {
    return false;
  }

  lexer->mark_end(lexer);
  lexer->result_symbol = T_EMBEDDED_URI;
  return true;
}

// Emit the closing `\`_` or `\`__` of an embedded URI reference.
static bool parse_reference_end_mark(RSTScanner* scanner)
{
  TSLexer* lexer = scanner->lexer;

  if (scanner->lookahead != '`' || !scanner->valid_symbols[T_REFERENCE_END_MARK]) {
    return false;
  }

  scanner->advance(scanner);

  if (scanner->lookahead != '_') {
    return false;
  }
  scanner->advance(scanner);

  // Anonymous embedded reference: trailing `__`.
  if (scanner->lookahead == '_') {
    scanner->advance(scanner);
  }

  if (!is_space(scanner->lookahead) && !is_end_char(scanner->lookahead)) {
    return false;
  }

  lexer->mark_end(lexer);
  lexer->result_symbol = T_REFERENCE_END_MARK;
  return true;
}

static bool parse_standalone_hyperlink(RSTScanner* scanner)
{
  const bool* valid_symbols = scanner->valid_symbols;

  if (!is_abc(scanner->lookahead) || !valid_symbols[T_STANDALONE_HYPERLINK]) {
    return false;
  }
  scanner->advance(scanner);
  return parse_inner_standalone_hyperlink(scanner);
}

static bool parse_inner_standalone_hyperlink(RSTScanner* scanner)
{
  TSLexer* lexer = scanner->lexer;

  // The cast to (char) is safe: is_alphanumeric is true only for ASCII
  // [0-9A-Za-z], which all fit in a single byte.
  enum { MAX_SCHEMA_LEN = 20 };
  char schema[MAX_SCHEMA_LEN];
  unsigned consumed_chars = 0;

  schema[consumed_chars++] = (char)scanner->previous;
  while (consumed_chars < MAX_SCHEMA_LEN && is_alphanumeric(scanner->lookahead)) {
    schema[consumed_chars++] = (char)scanner->lookahead;
    scanner->advance(scanner);
  }

  bool is_word = false;
  if (is_start_char(scanner->lookahead)) {
    lexer->mark_end(lexer);
    is_word = true;
  }

  bool is_valid = false;
  if (scanner->lookahead == ':') {
    is_valid = is_known_schema(schema, consumed_chars);
  } else if (scanner->lookahead == '@') {
    is_valid = true;
  }

  if (!is_valid) {
    if ((!is_space(scanner->lookahead) && !is_end_char(scanner->lookahead)) || is_internal_reference_char(scanner->lookahead)) {
      return parse_inner_reference(scanner);
    }

    return parse_text(scanner, !is_word);
  }

  scanner->advance(scanner);

  if (scanner->lookahead == '/') {
    scanner->advance(scanner);
  } else if (!is_alphanumeric(scanner->lookahead)) {
    return parse_text(scanner, !is_word);
  }

  consumed_chars = 0;
  bool is_escaped = false;
  while (true) {
    lexer->mark_end(lexer);
    if (scanner->lookahead == '\\') {
      scanner->advance(scanner);
      is_escaped = true;
    } else {
      is_escaped = false;
    }
    if (is_invalid_uri_char(scanner->lookahead)) {
      break;
    }
    if (is_space(scanner->lookahead)
        || (is_end_char(scanner->lookahead) && !is_escaped && scanner->lookahead != '/')) {
      if (is_end_char(scanner->lookahead)) {
        lexer->mark_end(lexer);
        scanner->advance(scanner);
        if (!is_alphanumeric(scanner->lookahead)) {
          lexer->result_symbol = T_STANDALONE_HYPERLINK;
          return true;
        }
      } else {
        break;
      }
    }
    scanner->advance(scanner);
    consumed_chars++;
  }

  if (consumed_chars > 0) {
    lexer->result_symbol = T_STANDALONE_HYPERLINK;
    return true;
  }

  return parse_text(scanner, !is_word);
}

static bool parse_role(RSTScanner* scanner)
{
  const bool* valid_symbols = scanner->valid_symbols;
  TSLexer* lexer = scanner->lexer;

  if (scanner->lookahead != ':'
      || (!valid_symbols[T_ROLE_NAME_SUFFIX] && !valid_symbols[T_ROLE_NAME_PREFIX])) {
    return false;
  }

  scanner->advance(scanner);

  // Mark the end of the word before going deeper.
  lexer->mark_end(lexer);

  if (is_space(scanner->lookahead) && valid_symbols[T_FIELD_MARK_END]) {
    // A marker with no value on its own line ends in a newline (or EOF).
    bool empty_marker = is_newline(scanner->lookahead) || scanner->lookahead == CHAR_EOF;
    // Consume all whitespaces.
    get_indent_level(scanner);
    lexer->mark_end(lexer);
    advance_to_next_line(scanner);

    // The first non-empty line after the field name marker determines the
    // indentation of the field body. Whether that line is separated from the
    // marker by a blank line matters for directive options (see helper).
    bool immediate_blank = is_newline(scanner->lookahead) || scanner->lookahead == CHAR_EOF;
    int indent = skip_blank_lines_get_indent(scanner);

    indent = field_body_indent(scanner, indent, empty_marker, immediate_blank);
    return push_indent(scanner, indent, T_FIELD_MARK_END);
  }

  if (is_alphanumeric(scanner->lookahead)) {
    bool ok = parse_inner_role(scanner);
    if (ok) {
      return true;
    }
  }

  return parse_text(scanner, false);
}

static bool parse_inner_role(RSTScanner* scanner)
{
  const bool* valid_symbols = scanner->valid_symbols;
  TSLexer* lexer = scanner->lexer;

  if (!is_alphanumeric(scanner->lookahead)
      || (!valid_symbols[T_ROLE_NAME_SUFFIX] && !valid_symbols[T_ROLE_NAME_PREFIX])) {
    return false;
  }
  // Mark the end at the previous character (`:`),
  // so that the role name is not included in the T_FIELD_MARK token.
  lexer->mark_end(lexer);
  bool ok = parse_role_name(scanner);
  if (ok) {
    if (scanner->lookahead == '`' && valid_symbols[T_ROLE_NAME_PREFIX]) {
      lexer->mark_end(lexer);
      scanner->advance(scanner);
      if (scanner->lookahead != '`') {
        // Single backtick: valid role prefix syntax :role:`...`
        lexer->result_symbol = T_ROLE_NAME_PREFIX;
        return true;
      }
      // Double backtick after role name is literal syntax, not a role prefix.
    }

    if (is_space(scanner->lookahead) && valid_symbols[T_FIELD_MARK]) {
      lexer->result_symbol = T_FIELD_MARK;
      return true;
    }

    if ((is_space(scanner->lookahead) || is_end_char(scanner->lookahead))
        && valid_symbols[T_ROLE_NAME_SUFFIX]) {
      lexer->mark_end(lexer);
      lexer->result_symbol = T_ROLE_NAME_SUFFIX;
      return true;
    }
  }
  if (valid_symbols[T_FIELD_MARK]) {
    ok = parse_inner_field_mark(scanner);
    if (ok) {
      return true;
    }
  }
  return false;
}

/// This function assumes the previous token was `:` and it's already consumed.
static bool parse_role_name(RSTScanner* scanner)
{
  if (!is_alphanumeric(scanner->lookahead)) {
    return false;
  }

  bool internal_symbol = true;
  while (is_alphanumeric(scanner->lookahead) || is_internal_reference_char(scanner->lookahead)) {
    if (is_internal_reference_char(scanner->lookahead)) {
      if (internal_symbol) {
        return false;
      }
      internal_symbol = true;
    } else {
      internal_symbol = false;
    }
    scanner->advance(scanner);
  }

  if (scanner->previous == ':') {
    return true;
  }

  return false;
}

/// Parse normal text.
///
/// Text nodes are separated by white spaces or a start char like `(`
static bool parse_text(RSTScanner* scanner, bool mark_end)
{
  TSLexer* lexer = scanner->lexer;
  const bool* valid_symbols = scanner->valid_symbols;
  if (!valid_symbols[T_TEXT]) {
    return false;
  }

  if (is_start_char(scanner->lookahead)) {
    // When characters were already consumed (parse_text is a fallback for
    // another parser that bailed out mid-token), end the text token before
    // the start char instead of consuming it: the next scan then begins at
    // the start char, so an escape sequence gets its own two-character
    // token rather than silently absorbing the preceding word.
    if (scanner->advanced_chars > 0) {
      if (mark_end) {
        lexer->mark_end(lexer);
      }
      lexer->result_symbol = T_TEXT;
      return true;
    }
    bool was_backslash = scanner->lookahead == '\\';
    scanner->advance(scanner);
    // Emit a distinct escape_sequence node when the parser expects one,
    // but only when the backslash actually escapes a character (not before
    // a newline or EOF, where RST treats the backslash as literal text).
    if (was_backslash && valid_symbols[T_ESCAPE_SEQUENCE]
        && !is_newline(scanner->lookahead) && scanner->lookahead != '\0') {
      scanner->advance(scanner);
      lexer->mark_end(lexer);
      lexer->result_symbol = T_ESCAPE_SEQUENCE;
      return true;
    }
    // RST backslash escape: pull the next character into the same text
    // token so the next scanner dispatch can't read it as inline markup
    // (e.g. ``\` `` must not open interpreted text).
    if (was_backslash && !is_newline(scanner->lookahead)) {
      scanner->advance(scanner);
    }
  } else {
    while (!is_space(scanner->lookahead)) {
      if (is_start_char(scanner->lookahead)) {
        break;
      }
      scanner->advance(scanner);
    }
  }

  if (mark_end) {
    lexer->mark_end(lexer);
  }
  lexer->result_symbol = T_TEXT;
  return true;
}
