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

#define MKV_ID_TAGS                 0x1254C367
#define MKV_ID_TAG                  0x7373
#define MKV_ID_TARGETS              0x63C0
#define MKV_ID_TARGETTYPEVALUE      0x68CA
#define MKV_ID_TAGTRACKUID          0x63C5
#define MKV_ID_TAGEDITIONUID        0x63C9
#define MKV_ID_TAGCHAPTERUID        0x63C4
#define MKV_ID_TAGATTACHMENTUID     0x63C6
#define MKV_ID_SIMPLETAG            0x67C8
#define MKV_ID_TAGNAME              0x45A3
#define MKV_ID_TAGLANGUAGE          0x447A
#define MKV_ID_TAGLANGUAGEBCP47     0x447B
#define MKV_ID_TAGSTRING            0x4487

#define MKV_SIZE_UNKNOWN            UINT64_MAX
#define MKV_MAX_CHAPTERS_SIZE       (16 * 1024 * 1024)
#define MKV_MAX_ATOM_DEPTH          16
#define MKV_MAX_TOP_LEVEL_ELEMENTS  100000
#define MKV_MAX_TAGS_ELEMENTS       16
#define MKV_MAX_TARGET_UIDS         1024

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

static void tag_free(hb_edition_tag_t *tag)
{
    if (tag == NULL)
    {
        return;
    }
    free(tag->data);
    free(tag->edition_uid);
    free(tag->chapter_uid);
    name_list_close(&tag->list_title);
    free(tag);
}

void hb_edition_tag_list_close(hb_list_t **_list)
{
    hb_list_t *list = *_list;
    hb_edition_tag_t *tag;
    if (list == NULL)
    {
        return;
    }
    while ((tag = hb_list_item(list, 0)) != NULL)
    {
        hb_list_rem(list, tag);
        tag_free(tag);
    }
    hb_list_close(_list);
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
/* Tags element parsing                                                     */
/* ---------------------------------------------------------------------- */

static int add_uid(uint64_t **uids, int *count, uint64_t uid)
{
    if (*count >= MKV_MAX_TARGET_UIDS)
    {
        return -1;
    }
    uint64_t *n = realloc(*uids, (*count + 1) * sizeof(**uids));
    if (n == NULL)
    {
        return -1;
    }
    n[(*count)++] = uid;
    *uids = n;
    return 0;
}

/* Parses the payload of a Matroska Tags element. Tags whose targets are
 * editions and/or chapters only are appended to list; tags for tracks,
 * attachments or the whole segment are not edition metadata and are left to
 * the normal metadata handling. *unsupported counts edition/chapter tags
 * that also target tracks or attachments, or use UID 0 ("all"); those are
 * not kept. Returns -1 if the element is malformed. */
int hb_mkv_parse_tags(const uint8_t *data, size_t size, hb_list_t *list,
                      int *unsupported)
{
    ebml_cursor_t c = { data, 0, size, 0 }, tag_c, child, item;
    uint32_t id, cid, iid;
    int error = 0;

    while (!error)
    {
        size_t start = c.pos;
        if (!ebml_next(&c, &id, &tag_c))
        {
            break;
        }
        if (id != MKV_ID_TAG)
        {
            continue;
        }
        hb_edition_tag_t *tag = calloc(1, sizeof(*tag));
        if (tag == NULL || (tag->list_title = hb_list_init()) == NULL)
        {
            tag_free(tag);
            return -1;
        }
        tag->type_value = 50;
        int other_target = 0;
        while (ebml_next(&tag_c, &cid, &child))
        {
            if (cid == MKV_ID_TARGETS)
            {
                while (ebml_next(&child, &iid, &item))
                {
                    uint64_t v = ebml_uint(&item);
                    if (iid == MKV_ID_TARGETTYPEVALUE)
                    {
                        tag->type_value = v;
                    }
                    else if (iid == MKV_ID_TAGEDITIONUID)
                    {
                        other_target |= v == 0;
                        error |= add_uid(&tag->edition_uid, &tag->edition_uid_count, v) < 0;
                    }
                    else if (iid == MKV_ID_TAGCHAPTERUID)
                    {
                        other_target |= v == 0;
                        error |= add_uid(&tag->chapter_uid, &tag->chapter_uid_count, v) < 0;
                    }
                    else if (iid == MKV_ID_TAGTRACKUID || iid == MKV_ID_TAGATTACHMENTUID)
                    {
                        other_target = 1;
                    }
                }
                error |= child.error;
            }
            else if (cid == MKV_ID_SIMPLETAG)
            {
                char *name = NULL, *string = NULL, *lang = NULL, *bcp47 = NULL;
                while (ebml_next(&child, &iid, &item))
                {
                    char **dst = iid == MKV_ID_TAGNAME ? &name :
                                 iid == MKV_ID_TAGSTRING ? &string :
                                 iid == MKV_ID_TAGLANGUAGE ? &lang :
                                 iid == MKV_ID_TAGLANGUAGEBCP47 ? &bcp47 : NULL;
                    if (dst != NULL && *dst == NULL)
                    {
                        *dst = ebml_string(&item);
                    }
                }
                error |= child.error;
                if (name != NULL && string != NULL && strcmp(name, "TITLE") == 0)
                {
                    add_name(tag->list_title, lang, bcp47, string);
                    lang = bcp47 = string = NULL;
                }
                free(name);
                free(string);
                free(lang);
                free(bcp47);
            }
        }
        error |= tag_c.error;
        if (error || tag->edition_uid_count + tag->chapter_uid_count == 0)
        {
            tag_free(tag);
            continue;
        }
        if (other_target)
        {
            (*unsupported)++;
            tag_free(tag);
            continue;
        }
        tag->size = tag_c.end - start;
        tag->data = malloc(tag->size);
        if (tag->data == NULL)
        {
            tag_free(tag);
            return -1;
        }
        memcpy(tag->data, data + start, tag->size);
        hb_list_add(list, tag);
    }
    return (error || c.error) ? -1 : 0;
}

/* ---------------------------------------------------------------------- */
/* Locating the Chapters and Tags elements in a file                        */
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

/* Reads the payload of the element with the given ID at pos (at most cap
 * bytes). Caller frees *data. */
static int read_element_at(FILE *f, off_t pos, uint32_t want, uint64_t cap,
                           uint8_t **data, uint64_t *size)
{
    uint32_t id;

    *data = NULL;
    if (fseeko(f, pos, SEEK_SET) != 0 || file_header(f, &id, size) < 0 ||
        id != want || *size == MKV_SIZE_UNKNOWN || *size > cap)
    {
        return -1;
    }
    *data = malloc(*size ? *size : 1);
    if (*data == NULL || fread(*data, 1, *size, f) != *size)
    {
        free(*data);
        *data = NULL;
        return -1;
    }
    return 0;
}

typedef struct
{
    off_t chapters;                         // 0 if not found
    off_t tags[MKV_MAX_TAGS_ELEMENTS];
    int   tags_count;
} level1_t;

static void add_level1(level1_t *l1, uint32_t id, off_t pos)
{
    if (id == MKV_ID_CHAPTERS && l1->chapters == 0)
    {
        l1->chapters = pos;
    }
    else if (id == MKV_ID_TAGS)
    {
        for (int ii = 0; ii < l1->tags_count; ii++)
        {
            if (l1->tags[ii] == pos)
            {
                return;
            }
        }
        if (l1->tags_count < MKV_MAX_TAGS_ELEMENTS)
        {
            l1->tags[l1->tags_count++] = pos;
        }
    }
}

/* Records the Chapters and Tags elements listed in the SeekHead at pos.
 * A SeekHead may point to a second SeekHead; that is followed once. */
static int seekhead_scan(FILE *f, off_t segment_data, off_t pos,
                         uint64_t size, int follow, level1_t *l1)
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
    off_t next_seekhead = 0;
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
        if (target == MKV_ID_SEEKHEAD)
        {
            if (next_seekhead == 0 && segment_data + (off_t)position != pos)
            {
                next_seekhead = segment_data + (off_t)position;
            }
        }
        else if (target <= UINT32_MAX)
        {
            add_level1(l1, (uint32_t)target, segment_data + (off_t)position);
        }
    }
    free(data);
    if (next_seekhead != 0 && follow)
    {
        uint32_t nid;
        uint64_t nsize;
        if (fseeko(f, next_seekhead, SEEK_SET) == 0 &&
            file_header(f, &nid, &nsize) == 0 && nid == MKV_ID_SEEKHEAD &&
            nsize != MKV_SIZE_UNKNOWN)
        {
            return seekhead_scan(f, segment_data, ftello(f), nsize, 0, l1);
        }
    }
    return 0;
}

int hb_mkv_read_editions(const char *path, hb_list_t *out, hb_list_t *tags_out)
{
    uint32_t id;
    uint64_t size;
    int ret = -1;
    hb_list_t *list, *tags;
    level1_t l1 = { 0 };
    FILE *f = hb_fopen(path, "rb");

    if (f == NULL)
    {
        return -1;
    }
    list = hb_list_init();
    tags = hb_list_init();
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

    // Walk the top level elements (headers only) and the first SeekHead.
    for (int count = 0; count < MKV_MAX_TOP_LEVEL_ELEMENTS; count++)
    {
        if (segment_end >= 0 && pos >= segment_end)
        {
            break;
        }
        if (fseeko(f, pos, SEEK_SET) != 0 || file_header(f, &id, &size) < 0)
        {
            break;              // end of file
        }
        off_t data = ftello(f);
        add_level1(&l1, id, pos);
        if (id == MKV_ID_SEEKHEAD && !seekhead_checked && size != MKV_SIZE_UNKNOWN)
        {
            seekhead_checked = 1;
            seekhead_scan(f, segment_data, data, size, 1, &l1);
        }
        if (size == MKV_SIZE_UNKNOWN || (uint64_t)INT64_MAX - (uint64_t)data < size)
        {
            // Can't skip an element of unknown size (live streams);
            // what follows is reachable through the SeekHead only.
            break;
        }
        pos = data + (off_t)size;
    }

    ret = 0;
    if (l1.chapters != 0)
    {
        uint8_t *payload;
        ret = read_element_at(f, l1.chapters, MKV_ID_CHAPTERS,
                              MKV_MAX_CHAPTERS_SIZE, &payload, &size);
        if (ret == 0)
        {
            ret = hb_mkv_parse_chapters(payload, size, list);
        }
        free(payload);
    }
    if (ret == 0 && tags_out != NULL && hb_list_count(list) > 0)
    {
        int unsupported = 0, bad = 0;
        for (int ii = 0; ii < l1.tags_count && !bad; ii++)
        {
            uint8_t *payload;
            bad = read_element_at(f, l1.tags[ii], MKV_ID_TAGS,
                                  MKV_MAX_CHAPTERS_SIZE, &payload, &size) < 0 ||
                  hb_mkv_parse_tags(payload, size, tags, &unsupported) < 0;
            free(payload);
        }
        if (bad)
        {
            hb_log("scan: malformed Matroska Tags element, edition and "
                   "chapter tags are ignored");
            hb_edition_tag_list_close(&tags);
            tags = hb_list_init();
        }
        if (unsupported)
        {
            hb_log("scan: %d edition/chapter tag(s) that also target tracks, "
                   "attachments or all editions are not supported and are "
                   "ignored", unsupported);
        }
    }

done:
    fclose(f);
    if (ret == 0)
    {
        hb_edition_t *edition;
        hb_edition_tag_t *tag;
        while ((edition = hb_list_item(list, 0)) != NULL)
        {
            hb_list_rem(list, edition);
            hb_list_add(out, edition);
        }
        while (tags_out != NULL && (tag = hb_list_item(tags, 0)) != NULL)
        {
            hb_list_rem(tags, tag);
            hb_list_add(tags_out, tag);
        }
    }
    // A malformed Chapters element yields no editions at all, never a
    // partial edition graph.
    hb_edition_list_close(&list);
    hb_edition_tag_list_close(&tags);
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

static int tag_targets_edition_only(const hb_edition_tag_t *tag, uint64_t uid)
{
    return tag->chapter_uid_count == 0 && tag->edition_uid_count == 1 &&
           tag->edition_uid[0] == uid;
}

const char * hb_edition_title(const hb_edition_t *edition, const hb_list_t *tags)
{
    const char *name = first_name(edition->list_name);
    if (*name || edition->uid == 0)
    {
        return name;
    }
    for (int ii = 0; ii < hb_list_count(tags); ii++)
    {
        hb_edition_tag_t *tag = hb_list_item(tags, ii);
        if (tag_targets_edition_only(tag, edition->uid) &&
            hb_list_count(tag->list_title) > 0)
        {
            return first_name(tag->list_title);
        }
    }
    return "";
}

void hb_edition_list_log(const hb_list_t *list, const hb_list_t *tags)
{
    for (int ii = 0; ii < hb_list_count(list); ii++)
    {
        hb_edition_t *edition = hb_list_item(list, ii);
        hb_log("scan: edition %d \"%s\": %s%s%s%d chapters (%d top level)",
               ii + 1, hb_edition_title(edition, tags),
               edition->ordered ? "ordered, " : "",
               edition->is_default ? "default, " : "",
               edition->hidden ? "hidden, " : "",
               count_atoms(edition->list_atom),
               hb_list_count(edition->list_atom));
    }
    for (int ii = 0; ii < hb_list_count(tags); ii++)
    {
        hb_edition_tag_t *tag = hb_list_item(tags, ii);
        hb_edition_name_t *title = hb_list_item(tag->list_title, 0);
        hb_log("scan: tag %d for %d edition(s), %d chapter(s), type %"PRIu64
               "%s%s%s%s%s", ii + 1, tag->edition_uid_count,
               tag->chapter_uid_count, tag->type_value,
               title ? ": TITLE \"" : "", title && title->name ? title->name : "",
               title ? "\"" : "",
               title && title->language ? " " : "",
               title && title->language ? title->language : "");
    }
}

/* ---------------------------------------------------------------------- */
/* Edition and chapter tags for the output                                  */
/* ---------------------------------------------------------------------- */

static int atoms_have_uid(const hb_list_t *atoms, uint64_t uid)
{
    for (int ii = 0; ii < hb_list_count(atoms); ii++)
    {
        hb_chapter_atom_t *atom = hb_list_item(atoms, ii);
        if (atom->uid == uid || atoms_have_uid(atom->list_atom, uid))
        {
            return 1;
        }
    }
    return 0;
}

int hb_edition_tags_serialize(const hb_list_t *editions, const hb_list_t *tags,
                              uint8_t **data, size_t *size)
{
    size_t total = 0;
    int kept = 0, dropped = 0;

    *data = NULL;
    *size = 0;
    for (int pass = 0; pass < 2; pass++)
    {
        for (int ii = 0; ii < hb_list_count(tags); ii++)
        {
            hb_edition_tag_t *tag = hb_list_item(tags, ii);
            int ok = 1;
            for (int jj = 0; ok && jj < tag->edition_uid_count; jj++)
            {
                ok = 0;
                for (int kk = 0; !ok && kk < hb_list_count(editions); kk++)
                {
                    hb_edition_t *edition = hb_list_item(editions, kk);
                    ok = edition->uid != 0 && edition->uid == tag->edition_uid[jj];
                }
            }
            for (int jj = 0; ok && jj < tag->chapter_uid_count; jj++)
            {
                ok = 0;
                for (int kk = 0; !ok && kk < hb_list_count(editions); kk++)
                {
                    hb_edition_t *edition = hb_list_item(editions, kk);
                    ok = atoms_have_uid(edition->list_atom, tag->chapter_uid[jj]);
                }
            }
            if (pass == 0)
            {
                kept    += ok;
                dropped += !ok;
                total   += ok ? tag->size : 0;
            }
            else if (ok)
            {
                memcpy(*data + *size, tag->data, tag->size);
                *size += tag->size;
            }
        }
        if (pass == 0)
        {
            if (dropped)
            {
                hb_log("mux: %d edition/chapter tag(s) target UIDs "
                       "that are not in the output, not written", dropped);
            }
            if (total == 0)
            {
                return 0;
            }
            *data = malloc(total);
            if (*data == NULL)
            {
                return -1;
            }
        }
    }
    return kept;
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

const char * hb_edition_job_reason(const hb_job_t *job)
{
    const char *why = NULL;
    const hb_title_t *title = job->title;
    hb_list_t *editions = title != NULL ? title->list_edition : NULL;

    if (!job->preserve_editions)
    {
        return NULL;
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
    return why;
}

int hb_edition_job_check(const hb_job_t *job)
{
    const char *why = hb_edition_job_reason(job);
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
