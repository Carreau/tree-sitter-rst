#ifndef TREE_SITTER_RST_SCANNER_H
#define TREE_SITTER_RST_SCANNER_H

// Maximum number of nested bodies (list items, block quotes, definitions...).
// Anything nested deeper than this is reported as an ERROR on purpose.
#define RST_SCANNER_STACK_MAX_CAPACITY 99

#include <tree_sitter/parser.h>

typedef struct RSTScanner RSTScanner;

/// Wrapper struct around ``TSLexer`` to track indentation levels.
struct RSTScanner {
  // Wrappers around the lexer.
  TSLexer* lexer;
  const bool* valid_symbols;

  int32_t lookahead;
  int32_t previous;
  // Number of characters consumed (via advance) since the start of the
  // current token. Leading skips reset it, so it is 0 exactly when the
  // next character consumed would be the first character of the token.
  unsigned advanced_chars;

  void (*advance)(RSTScanner* scanner);
  void (*skip)(RSTScanner* scanner);

  // Functions for the indentation levels.
  int* indent_stack;
  unsigned length;

  // Length of the indentation stack inside the directive whose option field
  // list is being parsed, or 0 when not in one. Used to
  // make a value-less option followed by a blank line end the option list (so
  // the indented block after it becomes the directive's content) instead of
  // greedily absorbing that block as the option's field body.
  unsigned options_depth;

  void (*push)(RSTScanner* scanner, int value);
  int (*pop)(RSTScanner* scanner);
  int (*back)(const RSTScanner* scanner);

  // Functions for the scanner.
  unsigned (*serialize)(RSTScanner* scanner, char* buffer);
  void (*deserialize)(RSTScanner* scanner, const char* buffer, unsigned length);
  bool (*scan)(RSTScanner* scanner);
};

static RSTScanner* new_rst_scanner();
static void destroy_rst_scanner(RSTScanner* scanner);

static void rst_scanner_advance(RSTScanner* scanner);
static void rst_scanner_skip(RSTScanner* scanner);

static void rst_scanner_push(RSTScanner* scanner, int value);
static int rst_scanner_pop(RSTScanner* scanner);
static int rst_scanner_back(const RSTScanner* scanner);

static unsigned rst_scanner_serialize(RSTScanner* scanner, char* buffer);
static void rst_scanner_deserialize(RSTScanner* scanner, const char* buffer, unsigned length);
static bool rst_scanner_scan(RSTScanner* scanner);

#endif /* ifndef TREE_SITTER_RST_SCANNER_H */
