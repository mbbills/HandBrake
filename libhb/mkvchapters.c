/* mkvchapters.c

   Copyright (c) 2003-2026 HandBrake Team
   This file is part of the HandBrake source code
   Homepage: <http://handbrake.fr/>.
   It may be used under the terms of the GNU General Public License v2.
   For full terms see the file COPYING file or visit http://www.gnu.org/licenses/gpl-2.0.html
 */

/*
 * Reader for the Matroska Chapters element (EditionEntry / ChapterAtom).
 *
 * libavformat exposes Matroska chapters as one flat AVChapter list: edition
 * UIDs and flags, nested atoms and chapter languages are dropped, and atoms
 * of later editions are discarded. That is enough for ordinary chapter
 * markers but loses ordered editions (several presentations of one stored
 * timeline). This file reads the edition graph directly from the source
 * file so libhb can recognise ordered editions and, when asked to preserve
 * them, refuse anything it cannot reproduce faithfully.
 *
 * Only the Chapters element is read (located through the SeekHead, or by
 * walking the top level elements of the Segment). Media data is never read.
 */

#include "handbrake/handbrake.h"
#include "handbrake/mkvchapters.h"

#define MKV_ID_EBML                 0x1A45DFA3
#define MKV_ID_SEGMENT              0x18538067
#define MKV_ID_SEEKHEAD             0x114D9B74
#define MKV_ID_SEEK                 0x4DBB
#define MKV_ID_SEEKID               0x53AB
#define MKV_ID_SEEKPOSITION         0x53AC
#define MKV_ID_CLUSTER              0x1F43B675
#define MKV_ID_CHAPTERS             0x1043A770
#define MKV_ID_EDITIONENTRY         0x45B9
#define MKV_ID_EDITIONUID           0x45BC
#define MKV_ID_EDITIONFLAGHIDDEN    0x45BD
#define MKV_ID_EDITIONFLAGDEFAULT   0x45DB
#define MKV_ID_EDITIONFLAGORDERED   0x45DD
#define MKV_ID_EDITIONDISPLAY       0x4520
#define MKV_ID_EDITIONSTRING        0x4521
#define MKV_ID_EDITIONLANGUAGEIETF  0x45E4
#define MKV_ID_CHAPTERATOM          0xB6
#define MKV_ID_CHAPTERUID           0x73C4
#define MKV_ID_CHAPTERTIMESTART     0x91
#define MKV_ID_CHAPTERTIMEEND       0x92
#define MKV_ID_CHAPTERFLAGHIDDEN    0x98
#define MKV_ID_CHAPTERFLAGENABLED   0x4598
#define MKV_ID_CHAPTERSEGMENTUUID   0x6E67
#define MKV_ID_CHAPTERSEGMENTEDUID  0x6EBC
#define MKV_ID_CHAPPROCESS          0x6944
#define MKV_ID_CHAPTERDISPLAY       0x80
#define MKV_ID_CHAPSTRING           0x85
#define MKV_ID_CHAPLANGUAGE         0x437C
#define MKV_ID_CHAPLANGUAGEBCP47    0x437D

#define MKV_SIZE_UNKNOWN            UINT64_MAX
#define MKV_MAX_CHAPTERS_SIZE       (16 * 1024 * 1024)
#define MKV_MAX_ATOM_DEPTH          16
#define MKV_MAX_TOP_LEVEL_ELEMENTS  100000

/* ---------------------------------------------------------------------- */
/* In-memory EBML cursor                                                   */
/* ---------------------------------------------------------------------- */

typedef struct
{
    const uint8_t *data;
    size_t         pos;
    size_t         end;
    int            error;
} ebml_cursor_t;

static int ebml_vint(ebml_cursor_t *c, uint64_t *value, int keep_marker)
{
    if (c->pos >= c->end)
    {
        return -1;
    }
    uint8_t first = c->data[c->pos];
    int length = 1;
    uint8_t mask = 0x80;
    while (length <= 8 && !(first & mask))
    {
        mask >>= 1;
        length++;
    }
    if (length > 8 || c->pos + length > c->end)
    {
        return -1;
    }
    uint64_t v = keep_marker ? first : (uint64_t)(first & (mask - 1));
    int all_ones = (first & (mask - 1)) == (uint8_t)(mask - 1);
    for (int ii = 1; ii < length; ii++)
    {
        uint8_t b = c->data[c->pos + ii];
        v = (v << 8) | b;
        all_ones = all_ones && b == 0xFF;
    }
    c->pos += length;
    *value = (!keep_marker && all_ones) ? MKV_SIZE_UNKNOWN : v;
    return 0;
}

/* Reads the next child header inside [c->pos, c->end); on return *child
 * covers only the child's payload and c->pos points past the child. */
static int ebml_next(ebml_cursor_t *c, uint32_t *id, ebml_cursor_t *child)
{
    uint64_t eid, size;
    if (c->pos >= c->end)
    {
        return 0;
    }
    if (ebml_vint(c, &eid, 1) < 0 || ebml_vint(c, &size, 0) < 0 ||
        eid > UINT32_MAX)
    {
        c->error = 1;
        return 0;
    }
    if (size == MKV_SIZE_UNKNOWN || size > c->end - c->pos)
    {
        // Unknown or overlong sizes are not valid inside Chapters
        c->error = 1;
        return 0;
    }
    *id = (uint32_t)eid;
    child->data  = c->data;
    child->pos   = c->pos;
    child->end   = c->pos + size;
    child->error = 0;
    c->pos += size;
    return 1;
}

static uint64_t ebml_uint(const ebml_cursor_t *c)
{
    uint64_t v = 0;
    size_t len = c->end - c->pos;
    if (len > 8)
    {
        len = 8;
    }
    for (size_t ii = 0; ii < len; ii++)
    {
        v = (v << 8) | c->data[c->pos + ii];
    }
    return v;
}

static char * ebml_string(const ebml_cursor_t *c)
{
    size_t len = c->end - c->pos;
    // Strings may be zero padded
    while (len > 0 && c->data[c->pos + len - 1] == 0)
    {
        len--;
    }
    char *s = malloc(len + 1);
    if (s != NULL)
    {
        memcpy(s, c->data + c->pos, len);
        s[len] = 0;
    }
    return s;
}

/* ---------------------------------------------------------------------- */
/* Object lifetime                                                          */
/* ---------------------------------------------------------------------- */

static void name_list_close(hb_list_t **_list)
{
    hb_list_t *list = *_list;
    hb_edition_name_t *name;
    if (list == NULL)
    {
        return;
    }
    while ((name = hb_list_item(list, 0)) != NULL)
    {
        hb_list_rem(list, name);
        free(name->language);
        free(name->language_ietf);
        free(name->name);
        free(name);
    }
    hb_list_close(_list);
}

static void atom_list_close(hb_list_t **_list)
{
    hb_list_t *list = *_list;
    hb_chapter_atom_t *atom;
    if (list == NULL)
    {
        return;
    }
    while ((atom = hb_list_item(list, 0)) != NULL)
    {
        hb_list_rem(list, atom);
        name_list_close(&atom->list_name);
        atom_list_close(&atom->list_atom);
        free(atom);
    }
    hb_list_close(_list);
}

void hb_edition_list_close(hb_list_t **_list)
{
    hb_list_t *list = *_list;
    hb_edition_t *edition;
    if (list == NULL)
    {
        return;
    }
    while ((edition = hb_list_item(list, 0)) != NULL)
    {
        hb_list_rem(list, edition);
        name_list_close(&edition->list_name);
        atom_list_close(&edition->list_atom);
        free(edition);
    }
    hb_list_close(_list);
}

int hb_edition_list_has_ordered(const hb_list_t *list)
{
    for (int ii = 0; ii < hb_list_count(list); ii++)
    {
        hb_edition_t *edition = hb_list_item(list, ii);
        if (edition->ordered)
        {
            return 1;
        }
    }
    return 0;
}

/* ---------------------------------------------------------------------- */
/* Chapters element parsing                                                 */
/* ---------------------------------------------------------------------- */

static void add_name(hb_list_t *list, char *language, char *language_ietf,
                     char *name)
{
    hb_edition_name_t *n = calloc(1, sizeof(*n));
    if (n == NULL)
    {
        free(language);
        free(language_ietf);
        free(name);
        return;
    }
    n->language      = language;
    n->language_ietf = language_ietf;
    n->name          = name;
    hb_list_add(list, n);
}

/* ChapterDisplay or EditionDisplay. Only the first ISO 639-2 and the first
 * BCP 47 language of a display are kept. */
static void parse_display(ebml_cursor_t *c, hb_list_t *list, int edition)
{
    ebml_cursor_t child;
    uint32_t id;
    char *string = NULL, *lang = NULL, *bcp47 = NULL;
    uint32_t string_id = edition ? MKV_ID_EDITIONSTRING : MKV_ID_CHAPSTRING;

    while (ebml_next(c, &id, &child))
    {
        if (id == string_id && string == NULL)
        {
            string = ebml_string(&child);
        }
        else if (!edition && id == MKV_ID_CHAPLANGUAGE && lang == NULL)
        {
            lang = ebml_string(&child);
        }
        else if (id == (edition ? MKV_ID_EDITIONLANGUAGEIETF :
                                  MKV_ID_CHAPLANGUAGEBCP47) && bcp47 == NULL)
        {
            bcp47 = ebml_string(&child);
        }
    }
    add_name(list, lang, bcp47, string != NULL ? string : strdup(""));
}

static hb_chapter_atom_t * parse_atom(ebml_cursor_t *c, int depth, int *error)
{
    ebml_cursor_t child;
    uint32_t id;
    hb_chapter_atom_t *atom = calloc(1, sizeof(*atom));

    if (atom == NULL)
    {
        *error = 1;
        return NULL;
    }
    atom->start     = -1;
    atom->end       = -1;
    atom->enabled   = 1;
    atom->list_name = hb_list_init();
    atom->list_atom = hb_list_init();

    while (ebml_next(c, &id, &child))
    {
        switch (id)
        {
            case MKV_ID_CHAPTERUID:
                atom->uid = ebml_uint(&child);
                break;
            case MKV_ID_CHAPTERTIMESTART:
                atom->start = (int64_t)(ebml_uint(&child) & INT64_MAX);
                break;
            case MKV_ID_CHAPTERTIMEEND:
                atom->end = (int64_t)(ebml_uint(&child) & INT64_MAX);
                break;
            case MKV_ID_CHAPTERFLAGHIDDEN:
                atom->hidden = !!ebml_uint(&child);
                break;
            case MKV_ID_CHAPTERFLAGENABLED:
                atom->enabled = !!ebml_uint(&child);
                break;
            case MKV_ID_CHAPTERSEGMENTUUID:
            case MKV_ID_CHAPTERSEGMENTEDUID:
                atom->flags |= HB_CHAPTER_ATOM_EXTERNAL_SEGMENT;
                break;
            case MKV_ID_CHAPPROCESS:
                atom->flags |= HB_CHAPTER_ATOM_COMMANDS;
                break;
            case MKV_ID_CHAPTERDISPLAY:
                parse_display(&child, atom->list_name, 0);
                break;
            case MKV_ID_CHAPTERATOM:
                if (depth >= MKV_MAX_ATOM_DEPTH)
                {
                    *error = 1;
                    break;
                }
                {
                    hb_chapter_atom_t *sub = parse_atom(&child, depth + 1, error);
                    if (sub != NULL)
                    {
                        hb_list_add(atom->list_atom, sub);
                    }
                }
                break;
            default:
                break;
        }
    }
    if (c->error)
    {
        *error = 1;
    }
    if (atom->start < 0)
    {
        // ChapterTimeStart is mandatory
        *error = 1;
    }
    return atom;
}

static hb_edition_t * parse_edition(ebml_cursor_t *c, int *error)
{
    ebml_cursor_t child;
    uint32_t id;
    hb_edition_t *edition = calloc(1, sizeof(*edition));

    if (edition == NULL)
    {
        *error = 1;
        return NULL;
    }
    edition->list_name = hb_list_init();
    edition->list_atom = hb_list_init();

    while (ebml_next(c, &id, &child))
    {
        switch (id)
        {
            case MKV_ID_EDITIONUID:
                edition->uid = ebml_uint(&child);
                break;
            case MKV_ID_EDITIONFLAGHIDDEN:
                edition->hidden = !!ebml_uint(&child);
                break;
            case MKV_ID_EDITIONFLAGDEFAULT:
                edition->is_default = !!ebml_uint(&child);
                break;
            case MKV_ID_EDITIONFLAGORDERED:
                edition->ordered = !!ebml_uint(&child);
                break;
            case MKV_ID_EDITIONDISPLAY:
                parse_display(&child, edition->list_name, 1);
                break;
            case MKV_ID_CHAPTERATOM:
            {
                hb_chapter_atom_t *atom = parse_atom(&child, 0, error);
                if (atom != NULL)
                {
                    hb_list_add(edition->list_atom, atom);
                }
            } break;
            default:
                break;
        }
    }
    if (c->error)
    {
        *error = 1;
    }
    return edition;
}

int hb_mkv_parse_chapters(const uint8_t *data, size_t size, hb_list_t *list)
{
    ebml_cursor_t c = { data, 0, size, 0 }, child;
    uint32_t id;
    int error = 0;

    while (ebml_next(&c, &id, &child))
    {
        if (id == MKV_ID_EDITIONENTRY)
        {
            hb_edition_t *edition = parse_edition(&child, &error);
            if (edition != NULL)
            {
                hb_list_add(list, edition);
            }
        }
    }
    return (error || c.error) ? -1 : 0;
}

/* ---------------------------------------------------------------------- */
/* Locating the Chapters element in a file                                  */
/* ---------------------------------------------------------------------- */

static int file_vint(FILE *f, uint64_t *value, int keep_marker)
{
    uint8_t buf[8];
    if (fread(buf, 1, 1, f) != 1)
    {
        return -1;
    }
    int length = 1;
    uint8_t mask = 0x80;
    while (length <= 8 && !(buf[0] & mask))
    {
        mask >>= 1;
        length++;
    }
    if (length > 8 ||
        (length > 1 && fread(buf + 1, 1, length - 1, f) != (size_t)length - 1))
    {
        return -1;
    }
    ebml_cursor_t c = { buf, 0, (size_t)length, 0 };
    return ebml_vint(&c, value, keep_marker);
}

static int file_header(FILE *f, uint32_t *id, uint64_t *size)
{
    uint64_t eid;
    if (file_vint(f, &eid, 1) < 0 || file_vint(f, size, 0) < 0 ||
        eid > UINT32_MAX)
    {
        return -1;
    }
    *id = (uint32_t)eid;
    return 0;
}

static int read_chapters_at(FILE *f, off_t pos, hb_list_t *list)
{
    uint32_t id;
    uint64_t size;

    if (fseeko(f, pos, SEEK_SET) != 0 || file_header(f, &id, &size) < 0 ||
        id != MKV_ID_CHAPTERS || size == MKV_SIZE_UNKNOWN ||
        size > MKV_MAX_CHAPTERS_SIZE)
    {
        return -1;
    }
    uint8_t *data = malloc(size ? size : 1);
    if (data == NULL)
    {
        return -1;
    }
    int ret = -1;
    if (fread(data, 1, size, f) == size)
    {
        ret = hb_mkv_parse_chapters(data, size, list);
    }
    free(data);
    return ret;
}

/* Returns the absolute position of the Chapters element listed in the
 * SeekHead at pos, 0 if it is not listed, -1 on error. A SeekHead may point
 * to a second SeekHead; that is followed once. */
static off_t seekhead_chapters(FILE *f, off_t segment_data, off_t pos,
                               uint64_t size, int follow)
{
    if (size > 1024 * 1024)
    {
        return -1;
    }
    uint8_t *data = malloc(size ? size : 1);
    if (data == NULL || fseeko(f, pos, SEEK_SET) != 0 ||
        fread(data, 1, size, f) != size)
    {
        free(data);
        return -1;
    }
    ebml_cursor_t c = { data, 0, size, 0 }, seek, item;
    uint32_t id, iid;
    off_t found = 0, next_seekhead = 0;
    while (ebml_next(&c, &id, &seek))
    {
        if (id != MKV_ID_SEEK)
        {
            continue;
        }
        uint64_t target = 0, position = UINT64_MAX;
        while (ebml_next(&seek, &iid, &item))
        {
            if (iid == MKV_ID_SEEKID)
            {
                target = ebml_uint(&item);
            }
            else if (iid == MKV_ID_SEEKPOSITION)
            {
                position = ebml_uint(&item);
            }
        }
        if (position > INT64_MAX - segment_data)
        {
            continue;
        }
        if (target == MKV_ID_CHAPTERS && found == 0)
        {
            found = segment_data + (off_t)position;
        }
        else if (target == MKV_ID_SEEKHEAD && next_seekhead == 0 &&
                 segment_data + (off_t)position != pos)
        {
            next_seekhead = segment_data + (off_t)position;
        }
    }
    free(data);
    if (found == 0 && next_seekhead != 0 && follow)
    {
        uint32_t nid;
        uint64_t nsize;
        if (fseeko(f, next_seekhead, SEEK_SET) == 0 &&
            file_header(f, &nid, &nsize) == 0 && nid == MKV_ID_SEEKHEAD &&
            nsize != MKV_SIZE_UNKNOWN)
        {
            return seekhead_chapters(f, segment_data, ftello(f), nsize, 0);
        }
    }
    return found;
}

int hb_mkv_read_editions(const char *path, hb_list_t *out)
{
    uint32_t id;
    uint64_t size;
    int ret = -1;
    hb_list_t *list;
    FILE *f = hb_fopen(path, "rb");

    if (f == NULL)
    {
        return -1;
    }
    list = hb_list_init();
    // EBML header
    if (file_header(f, &id, &size) < 0 || id != MKV_ID_EBML ||
        size == MKV_SIZE_UNKNOWN || fseeko(f, (off_t)size, SEEK_CUR) != 0)
    {
        goto done;
    }
    // First Segment only; linked segments are not supported
    if (file_header(f, &id, &size) < 0 || id != MKV_ID_SEGMENT)
    {
        goto done;
    }
    off_t segment_data = ftello(f);
    off_t segment_end  = (size == MKV_SIZE_UNKNOWN || size > INT64_MAX - segment_data) ?
                         -1 : segment_data + (off_t)size;
    off_t pos = segment_data;
    int seekhead_checked = 0;

    for (int count = 0; count < MKV_MAX_TOP_LEVEL_ELEMENTS; count++)
    {
        if (segment_end >= 0 && pos >= segment_end)
        {
            ret = 0;            // no Chapters element
            break;
        }
        if (fseeko(f, pos, SEEK_SET) != 0 || file_header(f, &id, &size) < 0)
        {
            ret = 0;            // end of file
            break;
        }
        off_t data = ftello(f);
        if (id == MKV_ID_CHAPTERS)
        {
            ret = read_chapters_at(f, pos, list);
            break;
        }
        if (id == MKV_ID_SEEKHEAD && !seekhead_checked && size != MKV_SIZE_UNKNOWN)
        {
            seekhead_checked = 1;
            off_t chapters = seekhead_chapters(f, segment_data, data, size, 1);
            if (chapters > 0)
            {
                ret = read_chapters_at(f, chapters, list);
                break;
            }
        }
        if (size == MKV_SIZE_UNKNOWN)
        {
            // Can't skip an element of unknown size (live streams);
            // chapters, if any, were not found before it.
            ret = 0;
            break;
        }
        if ((uint64_t)INT64_MAX - (uint64_t)data < size)
        {
            break;
        }
        pos = data + (off_t)size;
    }

done:
    fclose(f);
    if (ret == 0)
    {
        hb_edition_t *edition;
        while ((edition = hb_list_item(list, 0)) != NULL)
        {
            hb_list_rem(list, edition);
            hb_list_add(out, edition);
        }
    }
    // A malformed Chapters element yields no editions at all, never a
    // partial edition graph.
    hb_edition_list_close(&list);
    return ret;
}

/* ---------------------------------------------------------------------- */
/* Logging                                                                  */
/* ---------------------------------------------------------------------- */

static const char * first_name(hb_list_t *names)
{
    hb_edition_name_t *n = hb_list_item(names, 0);
    return (n != NULL && n->name != NULL) ? n->name : "";
}

static int count_atoms(hb_list_t *atoms)
{
    int count = hb_list_count(atoms);
    for (int ii = 0; ii < hb_list_count(atoms); ii++)
    {
        hb_chapter_atom_t *atom = hb_list_item(atoms, ii);
        count += count_atoms(atom->list_atom);
    }
    return count;
}

void hb_edition_list_log(const hb_list_t *list)
{
    for (int ii = 0; ii < hb_list_count(list); ii++)
    {
        hb_edition_t *edition = hb_list_item(list, ii);
        hb_log("scan: edition %d \"%s\": %s%s%s%d chapters (%d top level)",
               ii + 1, first_name(edition->list_name),
               edition->ordered ? "ordered, " : "",
               edition->is_default ? "default, " : "",
               edition->hidden ? "hidden, " : "",
               count_atoms(edition->list_atom),
               hb_list_count(edition->list_atom));
    }
}

/* ---------------------------------------------------------------------- */
/* Validation for job->preserve_editions                                    */
/* ---------------------------------------------------------------------- */

static int check_atoms(hb_list_t *atoms, int ordered, int top, const char **why)
{
    for (int ii = 0; ii < hb_list_count(atoms); ii++)
    {
        hb_chapter_atom_t *atom = hb_list_item(atoms, ii);
        if (atom->flags & HB_CHAPTER_ATOM_EXTERNAL_SEGMENT)
        {
            *why = "a chapter refers to another segment (linked files)";
            return -1;
        }
        if (atom->flags & HB_CHAPTER_ATOM_COMMANDS)
        {
            *why = "a chapter carries chapter commands (menus)";
            return -1;
        }
        if (ordered && top && (atom->end < 0 || atom->end <= atom->start))
        {
            *why = "an ordered chapter has no valid end time";
            return -1;
        }
        if (check_atoms(atom->list_atom, ordered, 0, why) < 0)
        {
            return -1;
        }
    }
    return 0;
}

int hb_edition_job_check(const hb_job_t *job)
{
    const char *why = NULL;
    const hb_title_t *title = job->title;
    hb_list_t *editions = title != NULL ? title->list_edition : NULL;

    if (!job->preserve_editions)
    {
        return 0;
    }
    if (!hb_edition_list_has_ordered(editions))
    {
        why = "the source has no ordered Matroska edition";
    }
    else if (!(job->mux & HB_MUX_MASK_MKV))
    {
        why = "ordered editions can only be written to MKV";
    }
    else if (job->chapter_start != 1 ||
             job->chapter_end != hb_list_count(title->list_chapter) ||
             job->pts_to_start || job->pts_to_stop ||
             job->frame_to_start || job->frame_to_stop ||
             job->start_at_preview)
    {
        why = "only complete titles can be encoded (no chapter, time, "
              "frame or preview range)";
    }
    else if (!(job->vcodec & (HB_VCODEC_X264_MASK | HB_VCODEC_X265_MASK |
                              HB_VCODEC_SVT_AV1_MASK)))
    {
        why = "the video encoder is not qualified to force keyframes at "
              "edition boundaries (x264, x265 and SVT-AV1 are)";
    }
    else if ((job->vcodec & HB_VCODEC_SVT_AV1_MASK) &&
             job->vquality <= HB_INVALID_VIDEO_QUALITY)
    {
        why = "SVT-AV1 forces keyframes only in constant quality mode";
    }
    else
    {
        for (int ii = 0; ii < hb_list_count(editions) && why == NULL; ii++)
        {
            hb_edition_t *edition = hb_list_item(editions, ii);
            check_atoms(edition->list_atom, edition->ordered, 1, &why);
        }
    }
    if (why == NULL)
    {
        return 0;
    }
    hb_error("Preserve editions: cannot preserve the source editions: %s", why);
    return -1;
}

/* ---------------------------------------------------------------------- */
/* Boundaries, time mapping and serialization                               */
/* ---------------------------------------------------------------------- */

static int cmp_int64(const void *a, const void *b)
{
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

int64_t * hb_edition_boundaries(const hb_list_t *editions, int *count)
{
    int n = 0, cap = 0;
    int64_t *list = NULL;

    for (int ii = 0; ii < hb_list_count(editions); ii++)
    {
        hb_edition_t *edition = hb_list_item(editions, ii);
        if (!edition->ordered)
        {
            continue;
        }
        // Only top level atoms of ordered editions define the route
        for (int jj = 0; jj < hb_list_count(edition->list_atom); jj++)
        {
            hb_chapter_atom_t *atom = hb_list_item(edition->list_atom, jj);
            if (n + 2 > cap)
            {
                cap = cap ? cap * 2 : 16;
                int64_t *tmp = realloc(list, cap * sizeof(*list));
                if (tmp == NULL)
                {
                    free(list);
                    *count = 0;
                    return NULL;
                }
                list = tmp;
            }
            list[n++] = atom->start;
            if (atom->end >= 0)
            {
                list[n++] = atom->end;
            }
        }
    }
    if (n == 0)
    {
        free(list);
        *count = 0;
        return NULL;
    }
    qsort(list, n, sizeof(*list), cmp_int64);
    int u = 1;
    for (int ii = 1; ii < n; ii++)
    {
        if (list[ii] != list[u - 1])
        {
            list[u++] = list[ii];
        }
    }
    *count = u;
    return list;
}

/* Maps a source time onto the output timeline: boundaries map exactly; any
 * other time keeps its distance to the closest boundary at or before it. */
static int64_t map_time(int64_t t, const int64_t *src, const int64_t *out,
                        int count)
{
    int ii = count - 1;
    while (ii > 0 && src[ii] > t)
    {
        ii--;
    }
    int64_t mapped = out[ii] + (t - src[ii]);
    return mapped < 0 ? 0 : mapped;
}

typedef struct
{
    uint8_t *data;
    size_t   size;
    size_t   alloc;
    int      error;
} ebml_buf_t;

static void eb_put(ebml_buf_t *b, const void *data, size_t size)
{
    if (b->error)
    {
        return;
    }
    if (b->size + size > b->alloc)
    {
        size_t alloc = b->alloc ? b->alloc : 1024;
        while (alloc < b->size + size)
        {
            alloc *= 2;
        }
        uint8_t *tmp = realloc(b->data, alloc);
        if (tmp == NULL)
        {
            b->error = 1;
            return;
        }
        b->data  = tmp;
        b->alloc = alloc;
    }
    memcpy(b->data + b->size, data, size);
    b->size += size;
}

static void eb_id(ebml_buf_t *b, uint32_t id)
{
    uint8_t buf[4];
    int len = id > 0xFFFFFF ? 4 : id > 0xFFFF ? 3 : id > 0xFF ? 2 : 1;
    for (int ii = 0; ii < len; ii++)
    {
        buf[ii] = id >> (8 * (len - 1 - ii));
    }
    eb_put(b, buf, len);
}

static void eb_size(ebml_buf_t *b, uint64_t size)
{
    uint8_t buf[8];
    int len = 1;
    // all ones is reserved for "unknown size"
    while (len < 8 && size >= (1ULL << (7 * len)) - 1)
    {
        len++;
    }
    for (int ii = 0; ii < len; ii++)
    {
        buf[ii] = size >> (8 * (len - 1 - ii));
    }
    buf[0] |= 0x80 >> (len - 1);
    eb_put(b, buf, len);
}

static void eb_element(ebml_buf_t *b, uint32_t id, const void *data, size_t size)
{
    eb_id(b, id);
    eb_size(b, size);
    eb_put(b, data, size);
}

static void eb_uint(ebml_buf_t *b, uint32_t id, uint64_t value)
{
    uint8_t buf[8];
    int len = 1;
    while (len < 8 && (value >> (8 * len)))
    {
        len++;
    }
    for (int ii = 0; ii < len; ii++)
    {
        buf[ii] = value >> (8 * (len - 1 - ii));
    }
    eb_element(b, id, buf, len);
}

static void eb_string(ebml_buf_t *b, uint32_t id, const char *value)
{
    eb_element(b, id, value, strlen(value));
}

static void eb_master(ebml_buf_t *b, uint32_t id, ebml_buf_t *child)
{
    if (child->error)
    {
        b->error = 1;
    }
    eb_element(b, id, child->data, child->size);
    free(child->data);
    memset(child, 0, sizeof(*child));
}

static void write_names(ebml_buf_t *b, const hb_list_t *names, int edition)
{
    for (int ii = 0; ii < hb_list_count(names); ii++)
    {
        hb_edition_name_t *name = hb_list_item(names, ii);
        ebml_buf_t d = {0};
        eb_string(&d, edition ? MKV_ID_EDITIONSTRING : MKV_ID_CHAPSTRING,
                  name->name ? name->name : "");
        if (!edition)
        {
            // ChapLanguage is mandatory (default "eng"); keep the source value
            eb_string(&d, MKV_ID_CHAPLANGUAGE,
                      name->language ? name->language : "eng");
        }
        if (name->language_ietf != NULL)
        {
            eb_string(&d, edition ? MKV_ID_EDITIONLANGUAGEIETF :
                                    MKV_ID_CHAPLANGUAGEBCP47,
                      name->language_ietf);
        }
        eb_master(b, edition ? MKV_ID_EDITIONDISPLAY : MKV_ID_CHAPTERDISPLAY, &d);
    }
}

static void write_atoms(ebml_buf_t *b, const hb_list_t *atoms,
                        const int64_t *src, const int64_t *out, int count,
                        uint64_t *next_uid)
{
    for (int ii = 0; ii < hb_list_count(atoms); ii++)
    {
        hb_chapter_atom_t *atom = hb_list_item(atoms, ii);
        ebml_buf_t a = {0};
        // ChapterUID is mandatory; the source's value is kept when present
        eb_uint(&a, MKV_ID_CHAPTERUID, atom->uid ? atom->uid : (*next_uid)++);
        eb_uint(&a, MKV_ID_CHAPTERTIMESTART, map_time(atom->start, src, out, count));
        if (atom->end >= 0)
        {
            eb_uint(&a, MKV_ID_CHAPTERTIMEEND, map_time(atom->end, src, out, count));
        }
        eb_uint(&a, MKV_ID_CHAPTERFLAGHIDDEN, atom->hidden);
        eb_uint(&a, MKV_ID_CHAPTERFLAGENABLED, atom->enabled);
        write_names(&a, atom->list_name, 0);
        write_atoms(&a, atom->list_atom, src, out, count, next_uid);
        eb_master(b, MKV_ID_CHAPTERATOM, &a);
    }
}

int hb_edition_serialize(const hb_list_t *editions, const int64_t *src,
                         const int64_t *out, int count,
                         uint8_t **data, size_t *size)
{
    ebml_buf_t b = {0};
    // Generated UIDs for atoms that had none; chosen far from small values
    // that sources commonly use.
    uint64_t next_uid = 0x4842000000000001ULL;

    *data = NULL;
    *size = 0;
    if (count <= 0)
    {
        return -1;
    }
    for (int ii = 0; ii < hb_list_count(editions); ii++)
    {
        hb_edition_t *edition = hb_list_item(editions, ii);
        ebml_buf_t e = {0};
        if (edition->uid)
        {
            eb_uint(&e, MKV_ID_EDITIONUID, edition->uid);
        }
        eb_uint(&e, MKV_ID_EDITIONFLAGHIDDEN, edition->hidden);
        eb_uint(&e, MKV_ID_EDITIONFLAGDEFAULT, edition->is_default);
        eb_uint(&e, MKV_ID_EDITIONFLAGORDERED, edition->ordered);
        write_names(&e, edition->list_name, 1);
        write_atoms(&e, edition->list_atom, src, out, count, &next_uid);
        eb_master(&b, MKV_ID_EDITIONENTRY, &e);
    }
    if (b.error)
    {
        free(b.data);
        return -1;
    }
    *data = b.data;
    *size = b.size;
    return 0;
}
