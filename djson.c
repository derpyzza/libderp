#include "derp.h"
#include <ctype.h>
#include <setjmp.h>
#include <stdlib.h>
#include <errno.h>

#define REC_LIMIT 512

typedef struct parser {
  dstr src;
  char * ptr;

  int line, col;

  int br_depth;
  jmp_buf err_jmp;
  djson_err err;
  bool strict;

  d_allocator alloc;
} parser;

static djson_node * _parse_array ( parser * p );
static djson_node * _parse_number( parser * p );
static djson_node * _parse_object( parser * p );
static djson_node * _parse_string( parser * p );
static djson_node * _parse_value ( parser * p );
static dstr _parse_string_raw ( parser * p );


static void _emit_error(parser * p, const char* msg) {
  #define BUFLEN 256
  char buf[BUFLEN];
  snprintf(buf, BUFLEN, "djson parse error on line %i, col %i: %s", p->line, p->col, msg);
  #undef BUFLEN
  
  dstr out = { 0 };
  isize len = strlen(buf);
  out.cptr = dalloc_calloc(p->alloc, len, 1);
  out.len = len;
  memcpy(out.cptr, buf, out.len);
  p->err.line = p->line;
  p->err.col = p->col;
  p->err.msg = out;
  p->err.had_err = true;

  longjmp(p->err_jmp, 1);
}

static bool _is_end(parser * p) {
  return p->ptr == NULL || (p->ptr - p->src.cptr) == p->src.len;
}

static char _peek_at(parser *p, isize off) {
  isize pos = (p->ptr - p->src.cptr) + off;
  return (pos >= 0 && pos < p->src.len) ? p->ptr[off] : '\0';
}
static char _peek(parser *p) {
  return _peek_at(p, 0);
}


static void _advance_by(parser *p, isize i) {
  for (isize k = 0; k < i && !_is_end(p); k++) {
    if (_peek(p) == '\n') { p->line++; p->col = 1; }
    else                 { p->col++; }
    p->ptr++;
  }
}

static void _advance(parser * p) {
  _advance_by(p, 1);
}

static void _skip_ws( parser * p ) {
  while(!_is_end(p)) {    
    if( isspace((u8)_peek(p)) ) {
      _advance(p);
    } else if (_peek_at(p, 0) == '/' && _peek_at(p, 1) == '/') {
      _advance_by(p, 2);
      while (!_is_end(p) && _peek(p) != '\n') {
        _advance(p);
      }
    } else if (_peek_at(p, 0) == '/' && _peek_at(p, 1) == '*') {
      _advance_by(p, 2);
      int depth = 1;
      while ( !_is_end(p) && depth > 0 ) {
        if (_peek_at(p, 0) == '/' && _peek_at(p, 1) == '*') {
          // Nested comment opening
          depth++;
          _advance_by(p, 2);
        } else if (_peek_at(p, 0) == '*' && _peek_at(p, 1) == '/') {
          // Comment closing
          depth--;
          _advance_by(p, 2);
        } else {
          _advance(p);
        }
      }
      if (depth > 0) {
        _emit_error(p, "Unterminated comment");
        return;
      }
    } else {
      break;
    }
  }  
}

static djson_node * _parse_array ( parser * p ) {
  // consume "["
  _advance(p);
  _skip_ws(p);

  p->br_depth++;
  if(p->br_depth >= REC_LIMIT) {
    _emit_error(p, "reached recursion limit, aborting");
  }

  int count = 0;
  int cap = 8;
  djson_node * children = dalloc_calloc(p->alloc, cap * sizeof(djson_node), 1);
  while(!_is_end(p) && _peek(p) != ']'){
    if(count >= cap) {
      cap *= 2;
      djson_node * new = dalloc_calloc(p->alloc, cap * sizeof(djson_node), 1);
      if(!new) {
        _emit_error(p, "Memory allocation error");
        return NULL;
      }
      memcpy(new, children, count * sizeof(djson_node));
      children = new;
    }

    djson_node * child = _parse_value(p);
    if(!child) return NULL;

    _skip_ws(p);
    children[count] = *child;
    count++;

    _skip_ws(p);
    if (_peek(p) == ',') {
      _advance(p);
      _skip_ws(p);
      if (p->strict && _peek(p) == ']') {
        _emit_error(p, "Trailing comma");
      }
    } else if (_peek(p) != ']') {
      if (p->strict) _emit_error(p, "Expected ',' or ']'");
    }
  }

  if(_is_end(p) || _peek(p) != ']') {
    _emit_error(p, "No closing bracket found");
    return NULL;
  }
  _advance(p);

  djson_node * arr = dalloc_calloc(p->alloc, sizeof(djson_node), 1);
  arr->type = DJSON_ARRAY;
  arr->val.arr.items = children;
  arr->val.arr.num_items = count;
  p->br_depth--;
  return arr;
}

#define NUM_MAX 64
static djson_node * _parse_number ( parser * p ) {
  isize n = 0;
  for (;;) {
    char c = _peek_at(p, n);
    if (isalnum((u8)c) || c == '.' || c == '+' || c == '-') {
      n++;
    } else {
      break;
    }
  }

  if (n == 0) {
    _emit_error(p, "Expected number");
  }

  if (n >= NUM_MAX) {
    _emit_error(p, "Number literal too long");
  }

  char buf[NUM_MAX];
  memcpy(buf, p->ptr, n);
  buf[n] = '\0';

  char *end;
  errno = 0;
  f64 val = strtod(buf, &end);
  if (end != buf + n) {
    _emit_error(p, "Invalid number");
  }
  if (errno == ERANGE) {
    _emit_error(p, "Number out of range");
  }

  _advance_by(p, n);

  djson_node *v = dalloc_calloc(p->alloc, sizeof(djson_node), 1);
  if (!v) {
    _emit_error(p, "Out of memory");
  }

  v->type = DJSON_NUMBER;
  v->val.num = val;
  return v;
}

static djson_node * _parse_object ( parser * p ) {
  // consume("{");
  _advance(p);
  _skip_ws(p);

  p->br_depth++;
  if(p->br_depth >= REC_LIMIT) {
    _emit_error(p, "reached recursion limit, aborting");
  }

  int count = 0;
  int cap = 8;
  djson_node * members = dalloc_calloc(p->alloc, cap * sizeof(djson_node), 1);
  if(!members) {
    _emit_error(p, "Memory allocation error");
    return NULL;
  }

  while(!_is_end(p) && _peek(p) != '}'){
    if(count >= cap) {
      cap *= 2;
      djson_node * new = dalloc_calloc(p->alloc, cap * sizeof(djson_node), 1);
      if(!new) {
        _emit_error(p, "memory allocation error boooo im sleepy");
        return NULL;
      }
      memcpy(new, members, count * sizeof(djson_node));
      members = new;
    }

    dstr key;
    if(_peek(p) == '\"' || _peek(p) == '\'') {
      key = _parse_string_raw(p);
    }
    // supports json5 style unquoted keys
    else if ( isalpha((u8)_peek(p)) || _peek(p) == '_' ) {
      char * first = p->ptr;
      while (isalnum((u8)_peek(p)) || _peek(p) == '_' || _peek(p) == '-') {
        _advance(p);
      }
      key.len = p->ptr - first;
      // allocate key string on the arena so the keys can outlive the json
      // source
      key.cptr = dalloc_calloc(p->alloc, key.len, 1);
      memcpy(key.cptr, first, key.len);
    } else {
      _emit_error(p, "Expected property key");
      return NULL;
    }
        
    _skip_ws(p);
    if (_peek(p) != ':') {
      _emit_error(p, "Expected ':'");
      return NULL;
    }
    _advance(p);
    _skip_ws(p);

    djson_node * val = _parse_value(p);
    if (!val) {
      return NULL;
    }

    val->key = key;
    members[count] = *val;

    count++;

    _skip_ws(p);
    if (_peek(p) == ',') {
      _advance(p);
      _skip_ws(p);
      if (p->strict && _peek(p) == '}') {
        _emit_error(p, "Trailing comma");
      }
    } else if (_peek(p) != '}') {
      if (p->strict) _emit_error(p, "Expected ',' or '}'");
    }
  }
    
  if (_is_end(p) || _peek(p) != '}') {
    _emit_error(p, "Expected '}'");
    return NULL;
  }
  _advance(p);
    
  djson_node *v = dalloc_calloc(p->alloc, sizeof(djson_node), 1);
  if (!v) {
    _emit_error(p, "Memory allocation error");
    return NULL;
  }

  v->type = DJSON_OBJECT;
  v->val.obj.items = members;
  v->val.obj.num_items = count;
  p->br_depth--;
  return v;
}

static int _hex_val(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

static u32 _read_hex4(parser *p) {
  u32 v = 0;
  for (int i = 0; i < 4; i++) {
    int h = _hex_val(_peek(p));
    if (h < 0) _emit_error(p, "Invalid \\u escape: expected 4 hex digits");
    v = (v << 4) | (u32)h;
    _advance(p);
  }
  return v;
}

// writes codepoint `cp` as UTF-8 into `out`
// returns number of bytes written
static isize _utf8_encode(u32 cp, char *out) {
  if (cp < 0x80) {
    out[0] = (char)cp;
    return 1;
  }
  if (cp < 0x800) {
    out[0] = (char)(0xC0 | (cp >> 6));
    out[1] = (char)(0x80 | (cp & 0x3F));
    return 2;
  }
  if (cp < 0x10000) {
    out[0] = (char)(0xE0 | (cp >> 12));
    out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[2] = (char)(0x80 | (cp & 0x3F));
    return 3;
  }
  out[0] = (char)(0xF0 | (cp >> 18));
  out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
  out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
  out[3] = (char)(0x80 | (cp & 0x3F));
  return 4;
}


static dstr _parse_string_raw ( parser * p ) {
  char quote = _peek(p);
  _advance(p);

  // find the closing quote and measure the raw length
  isize remaining = p->src.len - (p->ptr - p->src.cptr);
  isize raw = 0;
  while (raw < remaining && p->ptr[raw] != quote) {
    if (p->ptr[raw] == '\\') raw++;
    raw++;
  }
  if (raw >= remaining) _emit_error(p, "Unterminated string");

  char *buf = dalloc_alloc(p->alloc, raw > 0 ? raw : 1);
  if (!buf) {
    _emit_error(p, "Out of memory");
  }
  isize n = 0;
  const char *stop = p->ptr + raw;

  while (p->ptr < stop) {
    char c = _peek(p);

    if (c != '\\') {
      if (p->strict && (u8)c < 0x20) {
        _emit_error(p, "Unescaped control character in string");
      }
      buf[n++] = c;
      _advance(p);
      continue;
    }

    // backslash
    _advance(p);
    char e = _peek(p);
    // escape letter
    _advance(p);

    switch (e) {
      case '"':  buf[n++] = '"';  break;
      case '\\': buf[n++] = '\\'; break;
      case '/':  buf[n++] = '/';  break;
      case 'b':  buf[n++] = '\b'; break;
      case 'f':  buf[n++] = '\f'; break;
      case 'n':  buf[n++] = '\n'; break;
      case 'r':  buf[n++] = '\r'; break;
      case 't':  buf[n++] = '\t'; break;

      case '\'':
        if (p->strict) {
          _emit_error(p, "Invalid escape \\' in strict mode");
        }
        buf[n++] = '\'';
      break;

      case 'u': {
        u32 cp = _read_hex4(p);

        if (cp >= 0xD800 && cp <= 0xDBFF) {
          if (_peek(p) != '\\' || _peek_at(p, 1) != 'u') {
            _emit_error(p, "Unpaired high surrogate in \\u escape");
          }

          _advance_by(p, 2);

          u32 lo = _read_hex4(p); 
          if (lo < 0xDC00 || lo > 0xDFFF) {
            _emit_error(p, "Invalid low surrogate in \\u escape");
          }

          cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
        } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
          _emit_error(p, "Unpaired low surrogate in \\u escape");
        }

        n += _utf8_encode(cp, buf + n);
        break;
      }

      default:
        _emit_error(p, "Invalid escape sequence");
    }
  }

  // closing quote
  _advance(p);
  return (dstr){ .cptr = buf, .len = n };
}

static djson_node * _parse_string(parser *p) {
  dstr s = _parse_string_raw(p);
  djson_node *v = dalloc_calloc(p->alloc, sizeof(djson_node), 1);
  if (!v) _emit_error(p, "Out of memory");
  v->type = DJSON_STRING;
  v->val.str = s;
  return v;
}

static bool _match(parser *p, const char *lit) {
  isize n = strlen(lit);
  for (isize i = 0; i < n; i++) if (_peek_at(p, i) != lit[i]) return false;
  char c = _peek_at(p, n);
  return !(isalnum((u8)c) || c == '_');
}

static djson_node * _parse_value( parser * p ) {  
  _skip_ws(p);

  if ( _match(p, "true") ) {
    _advance_by(p, 4);
    djson_node * node = dalloc_calloc(p->alloc, sizeof(djson_node), 1);
    node->type = DJSON_TRUE;
    return node;
  }

  if ( _match(p, "false") ) {
    _advance_by(p, 5);
    djson_node * node = dalloc_calloc(p->alloc, sizeof(djson_node), 1);
    node->type = DJSON_FALSE;
    return node;
  }

  if ( _match(p, "null") ) {
    _advance_by(p, 4);
    djson_node * node = dalloc_calloc(p->alloc, sizeof(djson_node), 1);
    node->type = DJSON_NULL;
    return node;
  }

  if ( _peek(p) == '[' ) {
    return _parse_array(p);
  }

  if ( _peek(p) == '{' ) {
    return _parse_object(p);
  }

  if ( _peek(p) == '\"' || _peek(p) == '\'' ) {
    return _parse_string(p);
  }

  if ( d_char_is_digit(_peek(p)) || _peek(p) == '-' || _peek(p) == '+' || _peek(p) == '.' ) {
    return _parse_number(p);
  }

  _emit_error(p, "Invalid json");
  return NULL;
}

djson_node * djson_parse ( const char* path, d_allocator alloc, djson_err * err, bool strict ) {
  dstr data = dfile_read_alloc(path, alloc);
  return djson_parse_mem(data, alloc, err, strict);
}

djson_node * djson_parse_mem( dstr data, d_allocator alloc, djson_err * err, bool strict) {
  parser p = { 0 };
  p.alloc = alloc;
  p.src = data;
  p.ptr = data.cptr;
  p.line = 1;
  p.col = 1;
  p.strict = strict;

  if(setjmp(p.err_jmp) == 0) {
    djson_node *root = _parse_value(&p);
    _skip_ws(&p);
    if (!_is_end(&p)) {
      _emit_error(&p, "Unexpected data after root value");
    }
    return root;
  } else {
    if(err != NULL) {
      *err = p.err;
    }
    return NULL;
  }
}

const djson_node * djson_get (const djson_node * par, dstr key) {
  if(par == NULL) return NULL;
  if(par->type != DJSON_OBJECT) return NULL;
  if(par->val.obj.items == NULL) return NULL;

  for(int i = 0; i < par->val.obj.num_items; i++) {
    const djson_node * item = &par->val.obj.items[i];
    if(dstr_eq(item->key, key)) {
      return item;
    }
  }

  return NULL;
}

const djson_node * djson_at  (const djson_node * par, isize idx) {
  if(par == NULL) return NULL;
  if(par->type != DJSON_ARRAY) return NULL;
  if(par->val.arr.items == NULL) return NULL;
  if(idx < 0 || idx >= par->val.arr.num_items) return NULL;

  return &par->val.arr.items[idx];
}

bool djson_is (const djson_node * n, djson_type is) {
  return n && n->type == is;
}

bool djson_num (const djson_node * n, f64 * out) {
  if(n == NULL) return false;
  if(!djson_is(n, DJSON_NUMBER)) return false;
  *out = n->val.num;

  return true;
}

bool djson_str (const djson_node * n, dstr * out) {
  if(n == NULL) return false;
  if(!djson_is(n, DJSON_STRING)) return false;
  *out = n->val.str;

  return true;
}

bool djson_bool(const djson_node * n, bool * out) {
  if(n == NULL) return false;
  if(!(n->type == DJSON_TRUE || n->type == DJSON_FALSE)) return false;
  *out = n->type == DJSON_TRUE;

  return true;
}

f64  djson_num_or (const djson_node * par, f64 def) {
  f64 out = 0;
  return djson_num(par, &out) ? out : def;
}

dstr djson_str_or (const djson_node * par, dstr def) {
  dstr out = {0};
  return djson_str(par, &out) ? out : def;
}

bool djson_bool_or(const djson_node * par, bool def) {
  bool out = false;
  return djson_bool(par, &out) ? out : def;
}
