/*
   Internal file viewer for the Midnight Commander
   Function for search data

   Copyright (C) 1994-2026
   Free Software Foundation, Inc.

   Written by:
   Miguel de Icaza, 1994, 1995, 1998
   Janne Kukonlehto, 1994, 1995
   Jakub Jelinek, 1995
   Joseph M. Hinkle, 1996
   Norbert Warmuth, 1997
   Pavel Machek, 1998
   Roland Illig <roland.illig@gmx.de>, 2004, 2005
   Slava Zanko <slavazanko@google.com>, 2009
   Andrew Borodin <aborodin@vmail.ru>, 2009-2022
   Ilia Maslakov <il.smind@gmail.com>, 2009

   This file is part of the Midnight Commander.

   The Midnight Commander is free software: you can redistribute it
   and/or modify it under the terms of the GNU General Public License as
   published by the Free Software Foundation, either version 3 of the License,
   or (at your option) any later version.

   The Midnight Commander is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#include <config.h>

#include <stdio.h>   // sscanf()
#include <string.h>  // memchr(), memcmp()

#include "lib/global.h"
#include "lib/tty/tty.h"  // COLS
#include "lib/strutil.h"
#include "lib/util.h"      // size_trunc_len(), mc_time_elapsed()
#include "lib/charsets.h"  // cp_source
#include "lib/widget.h"

#include "src/setup.h"

#include "internal.h"

/*** global variables ****************************************************************************/

mcview_search_options_t mcview_search_options = {
    .type = MC_SEARCH_T_NORMAL,
    .case_sens = FALSE,
    .backwards = FALSE,
    .whole_words = FALSE,
    .all_codepages = FALSE,
    .ignore_accents = FALSE,
    .invert = FALSE,
};

/*** file scope macro definitions ****************************************************************/

/*** file scope type declarations ****************************************************************/

typedef struct
{
    simple_status_msg_t status_msg;  // base class

    WView *view;
    off_t offset;
    gint64 label_timestamp;  // when the searched amount was shown last
    off_t searched_end;      // end of the area searched by the last forward mcview_find()
} mcview_search_status_msg_t;

/*** forward declarations (file scope functions) *************************************************/

/*** file scope variables ************************************************************************/

// size of the chunks read by the fast plain ASCII search
#define MCVIEW_FAST_SEARCH_CHUNK (1024 * 1024)

static int search_cb_char_curr_index = -1;
static char search_cb_char_buffer[6];

/* --------------------------------------------------------------------------------------------- */
/*** file scope functions ************************************************************************/
/* --------------------------------------------------------------------------------------------- */

static int
mcview_search_status_update_cb (status_msg_t *sm)
{
    simple_status_msg_t *ssm = SIMPLE_STATUS_MSG (sm);
    mcview_search_status_msg_t *vsm = (mcview_search_status_msg_t *) sm;
    const char *text = mcview_status_text (vsm->view->last_search_string);
    int percent = -1;

    if (verbose)
        percent = mcview_calc_percent (vsm->view, vsm->offset);

    if (percent >= 0)
        label_set_textv (ssm->label, _ ("Searching %s: %3d%%"), text, percent);
    else if (verbose)
    {
        /* The size is unknown (data from a pipe): show how much has been searched, at most five
         * times a second, as this is called every few tens of kilobytes. */
        if (mc_time_elapsed (&vsm->label_timestamp, G_USEC_PER_SEC / 5))
        {
            char buffer[BUF_TINY];

            size_trunc_len (buffer, 5, vsm->offset, 0, panels_options.kilobyte_si);
            label_set_textv (ssm->label, _ ("Searching %s: %s"), text, buffer);
        }
    }
    else
        label_set_textv (ssm->label, _ ("Searching %s"), text);

    mcview_status_center_label (sm);

    return status_msg_common_update (sm);
}

/* --------------------------------------------------------------------------------------------- */

static void
mcview_search_update_steps (WView *view)
{
    off_t filesize;

    filesize = mcview_get_filesize (view);

    if (filesize != 0)
        view->update_steps = filesize / 100;
    else  // viewing a data stream, not a file
        view->update_steps = 40000;

    // Do not update the percent display but every 20 kb
    if (view->update_steps < 20000)
        view->update_steps = 20000;

    // Make interrupt more responsive
    if (view->update_steps > 40000)
        view->update_steps = 40000;
}

/* --------------------------------------------------------------------------------------------- */
/**
 * Prepare the fast path of mcview_find() if it can be used for this search. It handles the most
 * common cases only (the caller checks for a search in a file or in the data read from a pipe,
 * without whole words, all charsets, ignoring accents or nroff mode), either
 *  - normal (not regex/wildcard) search for a case sensitive string or a plain ASCII one: the
 *    search string is already in the charset of the file (see mcview_dialog_search()), so a case
 *    sensitive match is a byte match, while a case insensitive one needs Unicode case folding
 *    for non-ASCII characters;
 *  - hex search for hex bytes only (no quoted strings): the bytes are always matched exactly.
 * Everything else goes through the generic mc_search_run(), which fetches the data byte by byte
 * through mcview_search_cmd_callback() and is much slower.
 *
 * @param search   search
 * @param caseless set to TRUE if ASCII letters must be matched case insensitively
 * @return the bytes to search for, NULL if the fast path can't be used
 */

static GString *
mcview_fast_search_prepare (const mc_search_t *search, gboolean *caseless)
{
    const GString *str = search->original.str;
    GString *needle;
    gsize i;

    if (str == NULL || str->len == 0)
        return NULL;

    if (search->search_type == MC_SEARCH_T_NORMAL)
    {
        for (i = 0; i < str->len; i++)
            if (str->str[i] == '\n'
                || ((unsigned char) str->str[i] >= 0x80 && !search->is_case_sensitive))
                return NULL;

        *caseless = !search->is_case_sensitive;
        needle = mc_g_string_dup (str);
        if (*caseless)
            g_string_ascii_down (needle);
        return needle;
    }

    if (search->search_type == MC_SEARCH_T_HEX)
    {
        // same syntax as mc_search__hex_translate_to_regex(), but hex numbers only
        needle = g_string_sized_new (str->len / 2);
        for (i = 0; i < str->len;)
        {
            unsigned int val;
            int n;

            if (g_ascii_isspace (str->str[i]))
                i++;
            else if (sscanf (str->str + i, "%x%n", &val, &n) == 1 && val <= 255)
            {
                g_string_append_c (needle, (char) val);
                i += (gsize) n;
            }
            else
            {
                // quoted string or error: leave it to the generic search
                g_string_free (needle, TRUE);
                return NULL;
            }
        }
        if (needle->len == 0)
        {
            g_string_free (needle, TRUE);
            return NULL;
        }

        *caseless = FALSE;
        return needle;
    }

    return NULL;
}

/* --------------------------------------------------------------------------------------------- */
/** Returns the first @c in [@p, @end), or @end if there is none. */

static inline const char *
mcview_fast_search_next (const char *p, const char *end, char c)
{
    const char *q;

    q = memchr (p, c, (size_t) (end - p));
    return q != NULL ? q : end;
}

/* --------------------------------------------------------------------------------------------- */
/** Returns the last @c in [@begin, @p), or NULL if there is none. */

static inline const char *
mcview_fast_search_prev (const char *begin, const char *p, char c)
{
    while (p > begin)
        if (*--p == c)
            return p;
    return NULL;
}

/* --------------------------------------------------------------------------------------------- */
/**
 * Check whether @needle (in lower case if @caseless) is at @p. Its first byte is already matched.
 */

static inline gboolean
mcview_fast_search_match (const char *p, const char *needle, gsize needle_len, gboolean caseless)
{
    gsize i;

    if (!caseless)
        return memcmp (p + 1, needle + 1, needle_len - 1) == 0;

    for (i = 1; i < needle_len; i++)
    {
        char c = p[i];

        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
        if (c != needle[i])
            return FALSE;
    }

    return TRUE;
}

/* --------------------------------------------------------------------------------------------- */
/**
 * Find @needle in @hay, like memmem() (which isn't available everywhere). If @caseless, ASCII
 * letters are matched case insensitively and @needle must be in lower case: both cases of its
 * first byte are looked for with memchr(), which is much faster than folding the whole @hay.
 */

const char *
mcview_fast_search_find (const char *hay, gsize hay_len, const char *needle, gsize needle_len,
                         gboolean caseless)
{
    const char *end, *lower, *upper;
    const char c_lower = needle[0];
    const char c_upper = caseless ? g_ascii_toupper (c_lower) : c_lower;

    if (hay_len < needle_len)
        return NULL;

    end = hay + hay_len - needle_len + 1;  // the last possible start of a match + 1
    lower = mcview_fast_search_next (hay, end, c_lower);
    upper = c_upper != c_lower ? mcview_fast_search_next (hay, end, c_upper) : end;

    while (TRUE)
    {
        const char *p = MIN (lower, upper);

        if (p == end)
            return NULL;

        if (mcview_fast_search_match (p, needle, needle_len, caseless))
            return p;

        if (p == lower)
            lower = mcview_fast_search_next (p + 1, end, c_lower);
        else
            upper = mcview_fast_search_next (p + 1, end, c_upper);
    }
}

/* --------------------------------------------------------------------------------------------- */
/** Find the last @needle in @hay: the same as mcview_fast_search_find(), but backwards. */

static const char *
mcview_fast_search_find_last (const char *hay, gsize hay_len, const char *needle, gsize needle_len,
                              gboolean caseless)
{
    const char *end, *lower, *upper;
    const char c_lower = needle[0];
    const char c_upper = caseless ? g_ascii_toupper (c_lower) : c_lower;

    if (hay_len < needle_len)
        return NULL;

    end = hay + hay_len - needle_len + 1;  // the last possible start of a match + 1
    lower = mcview_fast_search_prev (hay, end, c_lower);
    upper = c_upper != c_lower ? mcview_fast_search_prev (hay, end, c_upper) : NULL;

    while (TRUE)
    {
        const char *p = MAX (lower, upper);  // NULL is less than any pointer into @hay

        if (p == NULL)
            return NULL;

        if (mcview_fast_search_match (p, needle, needle_len, caseless))
            return p;

        if (p == lower)
            lower = mcview_fast_search_prev (hay, p, c_lower);
        else
            upper = mcview_fast_search_prev (hay, p, c_upper);
    }
}

/* --------------------------------------------------------------------------------------------- */
/**
 * Read @len bytes at @pos of the file (or the growing buffer of a pipe) into @buf.
 *
 * @return the number of bytes read (less than @len at the end of the file), -1 on error
 */

gssize
mcview_fast_search_read (WView *view, off_t pos, char *buf, size_t len)
{
    size_t got = 0;

    if (view->growbuf_in_use)
        return (gssize) mcview_growbuf_copy (view, pos, buf, len);

    if (mc_lseek (view->ds_file_fd, pos, SEEK_SET) != pos)
        return -1;

    while (got < len)
    {
        const ssize_t n = mc_read (view->ds_file_fd, buf + got, len - got);

        if (n <= 0)
            break;
        got += (size_t) n;
    }

    return (gssize) got;
}

/* --------------------------------------------------------------------------------------------- */
/** Set the result of the fast search: the same fields (error) as mc_search_run(). */

static void
mcview_fast_search_set_result (mc_search_t *search, gboolean found, mc_search_error_t error)
{
    if (found)
        mc_search_set_error (search, MC_SEARCH_E_OK, NULL);
    else if (error == MC_SEARCH_E_NOTFOUND)
        mc_search_set_error (search, MC_SEARCH_E_NOTFOUND, "%s", _ (STR_E_NOTFOUND));
    else if (error == MC_SEARCH_E_ABORT)
        mc_search_set_error (search, MC_SEARCH_E_ABORT, NULL);
    else
        mc_search_set_error (search, error, "%s", unix_error_string (errno));
}

/* --------------------------------------------------------------------------------------------- */
/**
 * Fast path of mcview_find(): read the file (or the growing buffer of a pipe) in big chunks and
 * search the bytes directly. Case insensitive search matches ASCII letters only, which is enough
 * for an ASCII search string (see mcview_fast_search_prepare()).
 * Sets the same result fields (normal_offset, error) as mc_search_run().
 */

static gboolean
mcview_fast_search (mcview_search_status_msg_t *ssm, off_t search_start, off_t search_end,
                    gsize *len, const GString *needle_str, gboolean caseless)
{
    WView *view = ssm->view;
    mc_search_t *search = view->search;
    const char *const needle = needle_str->str;
    const gsize needle_len = needle_str->len;
    char *buf;
    gsize keep = 0;  // bytes kept from the previous chunk for matches across chunks
    off_t pos = search_start;
    gboolean found = FALSE;
    mc_search_error_t error = MC_SEARCH_E_NOTFOUND;

    buf = g_malloc (MCVIEW_FAST_SEARCH_CHUNK + needle_len);

    while (pos < search_end)
    {
        const size_t want = (size_t) MIN ((off_t) MCVIEW_FAST_SEARCH_CHUNK, search_end - pos);
        gssize got;
        const char *hit;
        gsize total;

        got = mcview_fast_search_read (view, pos, buf + keep, want);
        if (got < 0)
        {
            error = MC_SEARCH_E_INPUT;
            break;
        }
        if (got == 0)
            break;

        total = keep + (gsize) got;
        hit = mcview_fast_search_find (buf, total, needle, needle_len, caseless);
        if (hit != NULL)
        {
            search->normal_offset = pos - (off_t) keep + (hit - buf);
            search->start_buffer = search->normal_offset;
            *len = needle_len;
            found = TRUE;
            break;
        }

        pos += (off_t) got;
        keep = MIN (total, needle_len - 1);
        memmove (buf, buf + total - keep, keep);

        if (search->update_fn != NULL && search->update_fn (ssm, pos) == MC_SEARCH_CB_ABORT)
        {
            error = MC_SEARCH_E_ABORT;
            break;
        }
    }

    g_free (buf);

    ssm->searched_end = pos;

    mcview_fast_search_set_result (search, found, error);

    return found;
}

/* --------------------------------------------------------------------------------------------- */
/**
 * Fast path of mcview_find() for backward searches: the same as mcview_fast_search(), but finds
 * the last match that starts at @search_start or before it. The file is read backwards in big
 * chunks, each one with the first bytes of the next one, for matches across chunks.
 */

static gboolean
mcview_fast_search_backwards (mcview_search_status_msg_t *ssm, off_t search_start, off_t search_end,
                              gsize *len, const GString *needle_str, gboolean caseless)
{
    WView *view = ssm->view;
    mc_search_t *search = view->search;
    const char *const needle = needle_str->str;
    const gsize needle_len = needle_str->len;
    char *buf;
    off_t pos;
    gboolean found = FALSE;
    mc_search_error_t error = MC_SEARCH_E_NOTFOUND;

    // a match can start at search_start at most, but can end after it
    if (search_end > search_start + (off_t) needle_len)
        search_end = search_start + (off_t) needle_len;
    pos = search_end;

    buf = g_malloc (MCVIEW_FAST_SEARCH_CHUNK + needle_len);

    while (pos > 0)
    {
        const off_t chunk_start = MAX (0, pos - MCVIEW_FAST_SEARCH_CHUNK);
        // the chunk and the first bytes of the next one
        const off_t chunk_end = MIN (search_end, pos + (off_t) needle_len - 1);
        gssize got;
        const char *hit;

        got = mcview_fast_search_read (view, chunk_start, buf, (size_t) (chunk_end - chunk_start));
        if (got < 0)
        {
            error = MC_SEARCH_E_INPUT;
            break;
        }

        hit = mcview_fast_search_find_last (buf, (gsize) got, needle, needle_len, caseless);
        if (hit != NULL)
        {
            search->normal_offset = chunk_start + (hit - buf);
            search->start_buffer = search->normal_offset;
            *len = needle_len;
            found = TRUE;
            break;
        }

        pos = chunk_start;

        if (search->update_fn != NULL && search->update_fn (ssm, pos) == MC_SEARCH_CB_ABORT)
        {
            error = MC_SEARCH_E_ABORT;
            break;
        }
    }

    g_free (buf);

    mcview_fast_search_set_result (search, found, error);

    return found;
}

/* --------------------------------------------------------------------------------------------- */

/**
 * Search the line from @bol to @eol (after its newline) for a match that starts from @from to
 * @limit: the first one, or with @last the last one. The search reads one line at a time anyway
 * (a match doesn't go on in the next line).
 */

static gboolean
mcview_find_in_line (mcview_search_status_msg_t *ssm, off_t bol, off_t eol, off_t from,
                     off_t limit, gboolean last, gsize *len)
{
    WView *view = ssm->view;
    const gboolean line_begin = (view->search_line_type & MC_SEARCH_LINE_BEGIN) != 0;
    gboolean found = FALSE;
    off_t found_offset = 0;
    gsize found_len = 0;

    // a match at the beginning of the line only
    if (line_begin && from > bol)
        return FALSE;

    while (from < eol && from <= limit)
    {
        gsize match_len = 0;
        off_t offset;

        view->search_nroff_seq->index = from;
        mcview_nroff_seq_info (view->search_nroff_seq);

        if (!mc_search_run (view->search, (void *) ssm, from, eol - 1, &match_len))
        {
            if (view->search->error != MC_SEARCH_E_NOTFOUND)
                return FALSE;  // an error, or the user stopped the search
            break;
        }

        offset = view->search->normal_offset;
        if (offset > limit)
            break;

        found = TRUE;
        found_offset = offset;
        found_len = match_len;

        if (!last || line_begin)
            break;
        from = offset + 1;
    }

    if (found)
    {
        view->search->normal_offset = found_offset;
        *len = found_len;
        mc_search_set_error (view->search, MC_SEARCH_E_OK, NULL);
    }
    else
        mc_search_set_error (view->search, MC_SEARCH_E_NOTFOUND, "%s", _ (STR_E_NOTFOUND));

    return found;
}

/* --------------------------------------------------------------------------------------------- */

static gboolean
mcview_find (mcview_search_status_msg_t *ssm, off_t search_start, off_t search_end, gsize *len)
{
    WView *view = ssm->view;

    view->search_numNeedSkipChar = 0;
    search_cb_char_curr_index = -1;
    ssm->searched_end = search_end;

    // a search in a file or a pipe, without whole words, all charsets, ignoring accents or
    // nroff mode
    if ((view->datasource == DS_FILE || view->growbuf_in_use) && !view->mode_flags.nroff
        && view->search_line_type == 0 && !view->search->is_all_charsets
        && !view->search->whole_words && !view->search->ignore_accents)
    {
        gboolean caseless = FALSE;
        GString *needle;

        needle = mcview_fast_search_prepare (view->search, &caseless);
        if (needle != NULL)
        {
            gboolean found;

            if (mcview_search_options.backwards)
                found = mcview_fast_search_backwards (ssm, search_start, mcview_get_filesize (view),
                                                      len, needle, caseless);
            else
            {
                /* Data from a pipe: search up to the end of the data, not only the part already
                 * read, to read and search it in big chunks. */
                if (view->growbuf_in_use && search_end >= mcview_growbuf_filesize (view))
                    search_end = OFFSETTYPE_MAX;

                found = mcview_fast_search (ssm, search_start, search_end, len, needle, caseless);
            }
            g_string_free (needle, TRUE);
            return found;
        }
    }

    if (mcview_search_options.backwards)
    {
        /* Line by line backwards: the last match in each line that starts at search_start or
           before it (searching from each offset to the end of the data took a time growing with
           the square of the distance to the match, without showing the progress). */
        off_t bol = mcview_bol (view, search_start, 0);

        while (TRUE)
        {
            if (mcview_find_in_line (ssm, bol, mcview_eol (view, bol), bol, search_start, TRUE,
                                     len))
            {
                if (view->mode_flags.nroff)
                    view->search->normal_offset++;
                return TRUE;
            }

            if (view->search->error != MC_SEARCH_E_NOTFOUND || bol == 0)
                return FALSE;

            bol = mcview_bol (view, bol - 1, 0);
        }
    }

    if ((view->search_line_type & MC_SEARCH_LINE_BEGIN) != 0 && search_start != 0)
        search_start = mcview_eol (view, search_start);

    view->search_nroff_seq->index = search_start;
    mcview_nroff_seq_info (view->search_nroff_seq);

    return mc_search_run (view->search, (void *) ssm, search_start, search_end, len);
}

/* --------------------------------------------------------------------------------------------- */
/**
 * The next (or previous) line without a match from search_start, with the filter on a line shown
 * only: the whole line is the result.
 */

static gboolean
mcview_find_line_without (mcview_search_status_msg_t *ssm, off_t search_start, off_t search_end,
                          gsize *len)
{
    WView *view = ssm->view;
    const gboolean backwards = mcview_search_options.backwards;
    const gboolean filtered = mcview_filter_on (view);
    gboolean first = TRUE;
    off_t bol, eol = 0;
    guint i = 0;

    view->search_numNeedSkipChar = 0;
    search_cb_char_curr_index = -1;
    ssm->searched_end = search_end;

    /* the lines that start at search_start or after it (forwards), or the line of search_start
       and those before it (backwards) */
    bol = mcview_bol (view, search_start, 0);
    if (filtered)
    {
        i = mcview_filter_find (view, bol);
        if (i < view->filter_lines->len && mcview_filter_line (view, i) == bol
            && (backwards || bol < search_start))
            i++;
    }
    else if (!backwards && bol < search_start)
        bol = mcview_eol (view, search_start);

    while (TRUE)
    {
        gsize match_len;

        if (filtered)
        {
            if (backwards)
            {
                if (i == 0)
                    break;
                bol = mcview_filter_line (view, --i);
            }
            else
            {
                if (i >= view->filter_lines->len && mcview_filter_count (view, i + 1) <= i)
                    break;
                bol = mcview_filter_line (view, i++);
            }
        }
        else if (!first)
        {
            if (!backwards)
                bol = eol;
            else if (bol == 0)
                break;
            else
                bol = mcview_bol (view, bol - 1, 0);
        }
        first = FALSE;

        if (!backwards && bol >= search_end)
            break;

        eol = mcview_eol (view, bol);
        if (eol == bol)
            break;  // the end of the data

        if (view->search->update_fn != NULL
            && view->search->update_fn (ssm, bol) == MC_SEARCH_CB_ABORT)
        {
            mc_search_set_error (view->search, MC_SEARCH_E_ABORT, NULL);
            return FALSE;
        }

        if (!mcview_find_in_line (ssm, bol, eol, bol, eol, FALSE, &match_len))
        {
            off_t end = eol;
            int c;

            if (view->search->error != MC_SEARCH_E_NOTFOUND)
                return FALSE;

            // the line without its end
            while (end > bol && mcview_get_byte (view, end - 1, &c) && (c == '\n' || c == '\r'))
                end--;
            view->search->normal_offset = bol;
            *len = (gsize) (end - bol);
            mc_search_set_error (view->search, MC_SEARCH_E_OK, NULL);
            return TRUE;
        }
    }

    mc_search_set_error (view->search, MC_SEARCH_E_NOTFOUND, "%s", _ (STR_E_NOTFOUND));
    return FALSE;
}

/* --------------------------------------------------------------------------------------------- */
/** mcview_find(), but with the filter on in the lines shown only. */

static gboolean
mcview_find_shown (mcview_search_status_msg_t *ssm, off_t search_start, off_t search_end,
                   gsize *len)
{
    WView *view = ssm->view;
    off_t bol;
    guint i;

    if (mcview_search_options.invert && !view->mode_flags.hex)
        return mcview_find_line_without (ssm, search_start, search_end, len);

    if (!mcview_filter_on (view))
        return mcview_find (ssm, search_start, search_end, len);

    view->search_numNeedSkipChar = 0;
    search_cb_char_curr_index = -1;
    ssm->searched_end = search_end;

    // the first line shown from the line of search_start
    bol = mcview_bol (view, search_start, 0);
    i = mcview_filter_find (view, bol);

    if (mcview_search_options.backwards)
    {
        // that line if it is shown, and the lines shown before it
        if (i < view->filter_lines->len && mcview_filter_line (view, i) == bol)
            i++;

        while (i > 0)
        {
            bol = mcview_filter_line (view, --i);
            if (mcview_find_in_line (ssm, bol, mcview_eol (view, bol), bol, search_start, TRUE,
                                     len))
            {
                if (view->mode_flags.nroff)
                    view->search->normal_offset++;
                return TRUE;
            }
            if (view->search->error != MC_SEARCH_E_NOTFOUND)
                return FALSE;
        }
    }
    else
        for (;; i++)
        {
            if (i >= view->filter_lines->len && mcview_filter_count (view, i + 1) <= i)
                break;  // no more lines shown

            bol = mcview_filter_line (view, i);
            if (bol >= search_end)
                break;

            if (mcview_find_in_line (ssm, bol, mcview_eol (view, bol), MAX (bol, search_start),
                                     search_end, FALSE, len))
                return TRUE;
            if (view->search->error != MC_SEARCH_E_NOTFOUND)
                return FALSE;
        }

    mc_search_set_error (view->search, MC_SEARCH_E_NOTFOUND, "%s", _ (STR_E_NOTFOUND));
    return FALSE;
}

/* --------------------------------------------------------------------------------------------- */

static void
mcview_search_show_result (WView *view, size_t match_len)
{
    int nroff_len;

    nroff_len = view->mode_flags.nroff
        ? mcview__get_nroff_real_len (view, view->search->start_buffer,
                                      view->search->normal_offset - view->search->start_buffer)
        : 0;
    view->search_start = view->search->normal_offset + nroff_len;

    if (!view->mode_flags.hex)
        view->search_start++;

    nroff_len = view->mode_flags.nroff
        ? mcview__get_nroff_real_len (view, view->search_start - 1, match_len)
        : 0;
    view->search_end = view->search_start + match_len + nroff_len;

    mcview_moveto_match (view);
}

/* --------------------------------------------------------------------------------------------- */

static void
mcview_do_search (WView *view, off_t want_search_start)
{
    mcview_search_status_msg_t vsm;

    off_t search_start = 0;
    off_t orig_search_start = view->search_start;
    gboolean found = FALSE;

    size_t match_len;

    view->search_start = want_search_start;
    // to avoid infinite search loop we need to increase or decrease start offset of search

    if (view->search_start != 0)
    {
        if (!view->mode_flags.nroff)
            search_start = view->search_start + (mcview_search_options.backwards ? -2 : 0);
        else
        {
            if (mcview_search_options.backwards)
            {
                mcview_nroff_t *nroff;

                nroff = mcview_nroff_seq_new_num (view, view->search_start);
                if (mcview_nroff_seq_prev (nroff) != -1)
                    search_start = -(mcview__get_nroff_real_len (view, nroff->index - 1, 2)
                                     + nroff->char_length + 1);
                else
                    search_start = -2;

                mcview_nroff_seq_free (&nroff);
            }
            else
            {
                search_start = mcview__get_nroff_real_len (view, view->search_start + 1, 2);
            }
            search_start += view->search_start;
        }
    }

    if (mcview_search_options.backwards && search_start < 0)
        search_start = 0;

    // Compute the percent steps
    mcview_search_update_steps (view);

    view->update_activate = search_start;

    vsm.label_timestamp = 0;
    vsm.view = view;
    vsm.offset = search_start;

    status_msg_init (STATUS_MSG (&vsm), _ ("Search"), 1.0, simple_status_msg_init_cb,
                     mcview_search_status_update_cb, NULL);

    do
    {
        if (mcview_find_shown (&vsm, search_start, mcview_get_filesize (view), &match_len))
        {
            mcview_search_show_result (view, match_len);
            found = TRUE;
            break;
        }

        /* Search error is here.
         * MC_SEARCH_E_NOTFOUND: continue search
         * others: stop
         */
        if (view->search->error != MC_SEARCH_E_NOTFOUND)
            break;

        /* Continue with the data read in the meantime, overlapping the area searched so far for
         * matches across its end, but not before the start: a match there has already been found
         * (or skipped) and would be found again. */
        search_start =
            MAX (search_start, vsm.searched_end - (off_t) view->search->original.str->len);
    }
    // a backward search doesn't read more data from a pipe: search the data already read only
    while (!mcview_search_options.backwards && search_start > 0 && mcview_may_still_grow (view));

    // After mcview_may_still_grow (view) == FALSE, last chunk remains. Search there.
    if (view->growbuf_in_use && !found && view->search->error == MC_SEARCH_E_NOTFOUND
        && !mcview_search_options.backwards
        && mcview_find_shown (&vsm, search_start, mcview_get_filesize (view), &match_len))
    {
        mcview_search_show_result (view, match_len);
        found = TRUE;
    }

    status_msg_deinit (STATUS_MSG (&vsm));

    if (orig_search_start != 0 && (!found && view->search->error == MC_SEARCH_E_NOTFOUND)
        && !mcview_search_options.backwards)
    {
        view->search_start = orig_search_start;
        mcview_update (view);

        if (query_dialog (_ ("Search done"), _ ("Continue from beginning?"), D_NORMAL, 2,
                          _ ("&Yes"), _ ("&No"))
            != 0)
            found = TRUE;
        else
        {
            // continue search from beginning
            view->update_activate = 0;

            vsm.label_timestamp = 0;
            vsm.view = view;
            vsm.offset = 0;

            status_msg_init (STATUS_MSG (&vsm), _ ("Search"), 1.0, simple_status_msg_init_cb,
                             mcview_search_status_update_cb, NULL);

            // search from file begin up to initial search start position
            if (mcview_find_shown (&vsm, 0, orig_search_start, &match_len))
            {
                mcview_search_show_result (view, match_len);
                found = TRUE;
            }

            status_msg_deinit (STATUS_MSG (&vsm));
        }
    }

    if (!found)
    {
        view->search_start = orig_search_start;
        mcview_update (view);

        if (view->search->error == MC_SEARCH_E_NOTFOUND)
            message (D_NORMAL, _ ("Search"), "%s", _ (STR_E_NOTFOUND));
        else if (view->search->error_str != NULL)
            message (D_NORMAL, _ ("Search"), "%s", view->search->error_str);
    }

    view->dirty++;
}

/* --------------------------------------------------------------------------------------------- */
/*** public functions ****************************************************************************/
/* --------------------------------------------------------------------------------------------- */
/**
 * The search or filter string @text for the label of a status dialog, shortened if needed so that
 * the label fits on the screen. The result is valid until the next call.
 */

const char *
mcview_status_text (const char *text)
{
    // the dialog frame, the margins and the rest of the label ("Searching : 100%")
    return str_trunc (text, MAX (COLS - 12 - 20, 10));
}

/* --------------------------------------------------------------------------------------------- */
/**
 * Make the status dialog @sm wide enough for its label, and put the label in the middle: it is
 * created empty, so it would start in the middle.
 */

void
mcview_status_center_label (status_msg_t *sm)
{
    Widget *wd = WIDGET (sm->dlg);
    Widget *lw = WIDGET (SIMPLE_STATUS_MSG (sm)->label);
    WRect r;

    if (lw->rect.cols + 6 > wd->rect.cols)
    {
        r = wd->rect;
        r.cols = MIN (lw->rect.cols + 6, COLS);
        widget_set_size_rect (wd, &r);
    }

    r = lw->rect;
    r.x = wd->rect.x + (wd->rect.cols - r.cols) / 2;
    widget_set_size_rect (lw, &r);
    // clear what a longer text left there
    widget_draw (wd);
}

/* --------------------------------------------------------------------------------------------- */

gboolean
mcview_search_init (WView *view)
{
    view->search = mc_search_new (view->last_search_string, cp_source);

    view->search_nroff_seq = mcview_nroff_seq_new (view);

    if (view->search == NULL)
        return FALSE;

    view->search->search_type = mcview_search_options.type;
    view->search->is_all_charsets = mcview_search_options.all_codepages;
    view->search->is_case_sensitive = mcview_search_options.case_sens;
    view->search->whole_words = mcview_search_options.whole_words;
    view->search->ignore_accents = mcview_search_options.ignore_accents;
    view->search->search_fn = mcview_search_cmd_callback;
    view->search->update_fn = mcview_search_update_cmd_callback;

    view->search_line_type = mc_search_get_line_type (view->search);

    return TRUE;
}

/* --------------------------------------------------------------------------------------------- */

void
mcview_search_deinit (WView *view)
{
    mc_search_free (view->search);
    g_free (view->last_search_string);
    mcview_nroff_seq_free (&view->search_nroff_seq);
}

/* --------------------------------------------------------------------------------------------- */

mc_search_cbret_t
mcview_search_cmd_callback (const void *user_data, off_t char_offset, int *current_char)
{
    WView *view = ((const mcview_search_status_msg_t *) user_data)->view;

    // AB: FIXME
    //    view_read_continue (view, &view->search_onechar_info);
    if (!view->mode_flags.nroff)
    {
        mcview_get_byte (view, char_offset, current_char);
        return MC_SEARCH_CB_OK;
    }

    if (view->search_numNeedSkipChar != 0)
    {
        view->search_numNeedSkipChar--;
        return MC_SEARCH_CB_SKIP;
    }

    if (search_cb_char_curr_index == -1
        || search_cb_char_curr_index >= view->search_nroff_seq->char_length)
    {
        if (search_cb_char_curr_index != -1)
            mcview_nroff_seq_next (view->search_nroff_seq);

        search_cb_char_curr_index = 0;
        if (view->search_nroff_seq->char_length > 1)
            g_unichar_to_utf8 (view->search_nroff_seq->current_char, search_cb_char_buffer);
        else
            search_cb_char_buffer[0] = (char) view->search_nroff_seq->current_char;

        switch (view->search_nroff_seq->type)
        {
        case NROFF_TYPE_BOLD:
            view->search_numNeedSkipChar =
                view->search_nroff_seq->char_length + 1;  // letter + '\b'
            break;
        case NROFF_TYPE_UNDERLINE:
            view->search_numNeedSkipChar = 2;  // '_' + '\b'
            break;
        case NROFF_TYPE_BOLD_UNDERLINE:
            view->search_numNeedSkipChar =
                2 + view->search_nroff_seq->char_length + 1;  // '_' + '\b' + letter + '\b'
            break;
        default:
            break;
        }

        return MC_SEARCH_CB_INVALID;
    }

    *current_char = search_cb_char_buffer[search_cb_char_curr_index];
    search_cb_char_curr_index++;

    return (*current_char != -1) ? MC_SEARCH_CB_OK : MC_SEARCH_CB_INVALID;
}

/* --------------------------------------------------------------------------------------------- */

mc_search_cbret_t
mcview_search_update_cmd_callback (const void *user_data, off_t char_offset)
{
    status_msg_t *sm = STATUS_MSG (user_data);
    mcview_search_status_msg_t *vsm = (mcview_search_status_msg_t *) user_data;
    WView *view = vsm->view;
    gboolean do_update = FALSE;
    mc_search_cbret_t result = MC_SEARCH_CB_OK;

    vsm->offset = char_offset;

    if (mcview_search_options.backwards)
    {
        if (vsm->offset <= view->update_activate)
        {
            view->update_activate -= view->update_steps;

            do_update = TRUE;
        }
    }
    else
    {
        if (vsm->offset >= view->update_activate)
        {
            view->update_activate += view->update_steps;

            do_update = TRUE;
        }
    }

    if (do_update && sm->update (sm) == B_CANCEL)
        result = MC_SEARCH_CB_ABORT;

    // may be in future return from this callback will change current position in searching block.

    return result;
}

/* --------------------------------------------------------------------------------------------- */

/* Both views */
void
mcview_search (WView *view, gboolean start_search)
{
    off_t want_search_start = view->search_start;

    if (start_search)
    {
        if (mcview_dialog_search (view))
        {
            if (view->mode_flags.hex)
                want_search_start = view->hex_cursor;

            mcview_do_search (view, want_search_start);
        }
    }
    else
    {
        if (view->mode_flags.hex)
        {
            if (!mcview_search_options.backwards)
                want_search_start = view->hex_cursor + 1;
            else if (view->hex_cursor > 0)
                want_search_start = view->hex_cursor - 1;
            else
                want_search_start = 0;
        }

        mcview_do_search (view, want_search_start);
    }
}

/* --------------------------------------------------------------------------------------------- */
