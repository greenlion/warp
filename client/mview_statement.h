/* Copyright (c) 2026, Justin Swanhart and contributors.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License, version 2.0,
   as published by the Free Software Foundation.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License, version 2.0, for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA */

#ifndef MVIEW_STATEMENT_INCLUDED
#define MVIEW_STATEMENT_INCLUDED

/**
  @file client/mview_statement.h

  Recognizes the statements of materialized views in a binary log, as far as
  mysqlbinlog has to know them: what they do and with which views.
*/

#include <string.h>
#include <string>
#include <utility>
#include <vector>

#include "m_string.h"
#include "mysql/strings/m_ctype.h"

class Mview_statement
{
public:
  enum Kind { NONE, CREATE, ALTER, REFRESH, DROP, DROP_DATABASE };
  /** Schema (empty: the default one) and name */
  typedef std::pair<std::string, std::string> Name;

  Kind kind= NONE;
  /** For CREATE and ALTER: is the view REFRESH SYNCHRONOUS afterwards */
  bool synchronous= true;
  /** CREATE: a view that exists stays as it is */
  bool if_not_exists= false;
  std::vector<Name> names;

  Mview_statement(const char *query, size_t length, const CHARSET_INFO *cs)
    :m_pos(query), m_end(query + length), m_cs(cs)
  {
    next();
    if (is("CREATE"))
      parse_create();
    else if (is("ALTER"))
    {
      next();
      if (skip_materialized_view() && add_name())
      {
        kind= ALTER;
        parse_mode();
      }
    }
    else if (is("REFRESH"))
    {
      next();
      if (skip_materialized_view() && add_name())
        kind= REFRESH;
    }
    else if (is("DROP"))
      parse_drop();
  }

  bool is_mview() const { return kind != NONE && kind != DROP_DATABASE; }

private:
  enum Type { END, WORD, QUOTED, OTHER };
  const char *m_pos, *m_end;
  const CHARSET_INFO *m_cs;
  Type m_type= END;
  std::string m_text;

  static bool is_word_char(uchar c)
  {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '$' || c >= 0x80;
  }

  /** The length of the character at p: a byte of a longer one can be a quote */
  size_t char_length(const char *p) const
  {
    /* A single byte character set has no function for my_ismbchar() */
    const uint length= use_mb(m_cs) ? my_ismbchar(m_cs, p, m_end) : 0;
    return length ? length : 1;
  }

  void skip_space()
  {
    while (m_pos < m_end)
    {
      const size_t left= m_end - m_pos;
      if (strchr(" \t\r\n\f\v", *m_pos) && *m_pos)
        m_pos++;
      else if (*m_pos == '#' ||
               (left >= 3 && m_pos[0] == '-' && m_pos[1] == '-' &&
                (uchar) m_pos[2] <= ' '))
      {
        while (m_pos < m_end && *m_pos != '\n')
          m_pos++;
      }
      else if (left >= 2 && m_pos[0] == '*' && m_pos[1] == '/')
        m_pos+= 2;                              // end of an executable comment
      else if (left >= 2 && m_pos[0] == '/' && m_pos[1] == '*')
      {
        m_pos+= 2;
        if (m_pos < m_end && *m_pos == '!')
        {
          m_pos++;
          while (m_pos < m_end && *m_pos >= '0' && *m_pos <= '9')
            m_pos++;
          continue;
        }
        while (m_end - m_pos >= 2 && !(m_pos[0] == '*' && m_pos[1] == '/'))
          m_pos++;
        m_pos= m_end - m_pos >= 2 ? m_pos + 2 : m_end;
      }
      else
        break;
    }
  }

  void next()
  {
    skip_space();
    m_text.clear();
    if (m_pos >= m_end)
    {
      m_type= END;
      return;
    }
    const char quote= *m_pos;
    if (quote == '`' || quote == '"' || quote == '\'')
    {
      /* A string only matters for where it ends */
      m_type= quote == '\'' ? OTHER : QUOTED;
      for (m_pos++; m_pos < m_end; )
      {
        if (*m_pos == quote)
        {
          m_pos++;
          if (m_pos >= m_end || *m_pos != quote)
            break;
        }
        else if (*m_pos == '\\' && quote == '\'' && m_end - m_pos > 1)
          m_pos++;
        const size_t length= char_length(m_pos);
        m_text.append(m_pos, length);
        m_pos+= length;
      }
      return;
    }
    if (is_word_char(quote))
    {
      m_type= WORD;
      while (m_pos < m_end && is_word_char(*m_pos))
      {
        const size_t length= char_length(m_pos);
        m_text.append(m_pos, length);
        m_pos+= length;
      }
      return;
    }
    m_type= OTHER;
    m_text= *m_pos++;
  }

  bool is(const char *word) const
  {
    return m_type == WORD &&
           !strcasecmp(m_text.c_str(), word);
  }
  bool is_char(char c) const
  { return m_type == OTHER && m_text.length() == 1 && m_text[0] == c; }

  bool skip_materialized_view()
  {
    if (!is("MATERIALIZED"))
      return false;
    next();
    if (!is("VIEW"))
      return false;
    next();
    return true;
  }

  bool add_name()
  {
    if (m_type != WORD && m_type != QUOTED)
      return false;
    Name name("", m_text);
    next();
    if (is_char('.'))
    {
      next();
      if (m_type != WORD && m_type != QUOTED)
        return false;
      name= Name(name.second, m_text);
      next();
    }
    names.push_back(name);
    return true;
  }

  /** REFRESH SYNCHRONOUS or REFRESH MANUAL before the AS of the query */
  void parse_mode()
  {
    int depth= 0;
    for (; m_type != END; next())
    {
      if (is_char('('))
        depth++;
      else if (is_char(')'))
        depth--;
      else if (depth == 0 && is("AS"))
        return;
      else if (depth == 0 && is("REFRESH"))
      {
        next();
        synchronous= !is("MANUAL");
        return;
      }
    }
  }

  void parse_create()
  {
    /* Clauses before MATERIALIZED would be refused, OR REPLACE too */
    next();
    if (!skip_materialized_view())
      return;
    if (is("IF"))
    {
      if_not_exists= true;
      next();
      next();
      next();
    }
    if (!add_name())
      return;
    kind= CREATE;
    parse_mode();
  }

  void parse_drop()
  {
    next();
    const bool database= is("DATABASE") || is("SCHEMA");
    if (database)
      next();
    else if (!skip_materialized_view())
      return;
    if (is("IF"))
    {
      next();
      next();
    }
    while (add_name() && !database && is_char(','))
      next();
    if (!names.empty())
      kind= database ? DROP_DATABASE : DROP;
  }
};

#endif /* MVIEW_STATEMENT_INCLUDED */
