// --------------------------------------------------------------------------------------------------------------------
// <copyright file="SourceEdition.cs" company="HandBrake Project (https://handbrake.fr)">
//   This file is part of the HandBrake source code - It may be used under the terms of the GNU General Public License.
// </copyright>
// <summary>
//   A Matroska edition (EditionEntry) of the source, as reported by the scan (EditionList).
// </summary>
// --------------------------------------------------------------------------------------------------------------------

namespace HandBrake.Interop.Interop.Json.Scan
{
    using System.Collections.Generic;

    /// <summary>
    /// A Matroska edition of the source. Times are Matroska nanoseconds as stored in the source.
    /// </summary>
    public class SourceEdition
    {
        /// <summary>
        /// Gets or sets the EditionUID (unsigned 64 bit, as a decimal string).
        /// </summary>
        public string UID { get; set; }

        public bool Ordered { get; set; }

        public bool Default { get; set; }

        public bool Hidden { get; set; }

        /// <summary>
        /// Gets or sets the label to show: the first EditionDisplay name, else the first TITLE tag
        /// that targets only this edition, else empty. Never invented.
        /// </summary>
        public string Title { get; set; }

        public List<SourceEditionName> Names { get; set; }

        public List<SourceEditionName> TagTitles { get; set; }

        public List<SourceEditionChapter> Chapters { get; set; }
    }

    /// <summary>
    /// A name in one language (EditionDisplay, ChapterDisplay or a TITLE tag).
    /// </summary>
    public class SourceEditionName
    {
        public string Name { get; set; }

        public string Language { get; set; }

        public string LanguageIETF { get; set; }
    }

    /// <summary>
    /// A ChapterAtom of an edition (nested atoms in Chapters).
    /// </summary>
    public class SourceEditionChapter
    {
        public string UID { get; set; }

        public long Start { get; set; }

        /// <summary>
        /// Gets or sets the end time, null when the source has no ChapterTimeEnd.
        /// </summary>
        public long? End { get; set; }

        public bool Hidden { get; set; }

        public bool Enabled { get; set; }

        public bool ExternalSegment { get; set; }

        public bool Commands { get; set; }

        public List<SourceEditionName> Names { get; set; }

        public List<SourceEditionChapter> Chapters { get; set; }
    }
}
