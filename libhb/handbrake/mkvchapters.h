/* mkvchapters.h

   Copyright (c) 2003-2026 HandBrake Team
   This file is part of the HandBrake source code
   Homepage: <http://handbrake.fr/>.
   It may be used under the terms of the GNU General Public License v2.
   For full terms see the file COPYING file or visit http://www.gnu.org/licenses/gpl-2.0.html
 */

#ifndef HANDBRAKE_MKVCHAPTERS_H
#define HANDBRAKE_MKVCHAPTERS_H

#include "handbrake/common.h"

/* Parses the payload of a Matroska Chapters element and appends
 * hb_edition_t items to list. Returns 0 on success, -1 if the element is
 * malformed (items parsed so far are still appended). */
int  hb_mkv_parse_chapters(const uint8_t *data, size_t size, hb_list_t *list);

/* Parses the payload of a Matroska Tags element; see mkvchapters.c. */
int  hb_mkv_parse_tags(const uint8_t *data, size_t size, hb_list_t *list,
                       int *unsupported);

/* Reads the editions of a Matroska/WebM file and appends them to list, and
 * (if tags is not NULL and there are editions) the Tags that target
 * editions or chapters only to tags. Returns 0 if the file was read (nothing
 * is appended if it has no Chapters element), -1 on error, in which case
 * nothing is appended. A malformed Tags element only drops the tags. */
int  hb_mkv_read_editions(const char *path, hb_list_t *list, hb_list_t *tags);

void hb_edition_list_log(const hb_list_t *list, const hb_list_t *tags);

/* The edition's first EditionDisplay name, else the first TITLE of a tag
 * that targets only this edition, else "". Never invented. */
const char * hb_edition_title(const hb_edition_t *edition, const hb_list_t *tags);

/* Concatenates the tags (complete Tag elements, as stored) whose every
 * target UID exists in editions. Returns the number of tags written, -1 on
 * error. Caller frees *data. */
int  hb_edition_tags_serialize(const hb_list_t *editions, const hb_list_t *tags,
                               uint8_t **data, size_t *size);

/* Returns 0 if job->preserve_editions is off or can be honoured, otherwise
 * logs the reason and returns -1. */
int  hb_edition_job_check(const hb_job_t *job);

/* Sorted, de-duplicated start and end times (ns) of the top level chapters
 * of every ordered edition: the points where playback may jump, which must
 * be keyframes in the output. Caller frees. NULL/0 if there are none. */
int64_t * hb_edition_boundaries(const hb_list_t *editions, int *count);

/* Serializes all editions as EditionEntry elements (the payload of a
 * Matroska Chapters element). src[]/out[] map each boundary (ns) to its
 * output time (ns); other times keep their distance to the closest boundary
 * at or before them. Caller frees *data. */
int hb_edition_serialize(const hb_list_t *editions, const int64_t *src,
                         const int64_t *out, int count,
                         uint8_t **data, size_t *size);

#endif // HANDBRAKE_MKVCHAPTERS_H
