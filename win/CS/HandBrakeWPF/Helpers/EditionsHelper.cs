// --------------------------------------------------------------------------------------------------------------------
// <copyright file="EditionsHelper.cs" company="HandBrake Project (http://handbrake.fr)">
//   This file is part of the HandBrake source code - It may be used under the terms of the GNU General Public License.
// </copyright>
// <summary>
//   Checks a job that keeps the source's ordered Matroska editions before it is queued.
// </summary>
// --------------------------------------------------------------------------------------------------------------------

namespace HandBrakeWPF.Helpers
{
    using System.Collections.Generic;
    using System.Linq;

    using HandBrake.Interop.Interop.Json.Scan;

    using HandBrakeWPF.Model.Video;
    using HandBrakeWPF.Properties;
    using HandBrakeWPF.Services.Encode.Model;
    using HandBrakeWPF.Services.Encode.Model.Models;
    using HandBrakeWPF.Services.Scan.Model;

    /// <summary>
    /// Mirrors libhb's hb_edition_job_check() so the user sees why a job can't keep the editions before it is
    /// queued. libhb still checks every job and refuses (never flattens) one it can't honour.
    /// </summary>
    public static class EditionsHelper
    {
        /// <summary>
        /// Returns null if the task can keep the title's editions (or doesn't ask to), else the reason it can't.
        /// </summary>
        public static string GetRefusalReason(EncodeTask task, Title title)
        {
            if (task == null || !task.PreserveEditions)
            {
                return null;
            }

            if (title == null || !title.HasOrderedEditions)
            {
                return Resources.PreserveEditions_NoOrdered;
            }

            if (task.OutputFormat != OutputFormat.Mkv)
            {
                return Resources.PreserveEditions_NeedMkv;
            }

            if (task.PointToPointMode != PointToPointMode.Chapters || task.StartPoint != 1
                || task.EndPoint != title.Chapters.Count)
            {
                return Resources.PreserveEditions_CompleteTitle;
            }

            if (task.VideoEncoder == null || !(task.VideoEncoder.IsX264 || task.VideoEncoder.IsX265 || task.VideoEncoder.IsSVTAV1))
            {
                return Resources.PreserveEditions_Encoder;
            }

            if (task.VideoEncoder.IsSVTAV1 && task.VideoEncodeRateType != VideoEncodeRateType.ConstantQuality)
            {
                return Resources.PreserveEditions_SvtQuality;
            }

            foreach (SourceEdition edition in title.Editions)
            {
                string reason = CheckChapters(edition.Chapters, edition.Ordered, true);
                if (reason != null)
                {
                    return reason;
                }
            }

            return null;
        }

        /// <summary>
        /// The labels of the source's editions, as scanned. An edition without a name is shown by its number.
        /// </summary>
        public static string Describe(Title title)
        {
            if (title?.Editions == null || title.Editions.Count == 0)
            {
                return null;
            }

            return string.Join(", ", title.Editions.Select((e, i) =>
                (string.IsNullOrEmpty(e.Title) ? string.Format(Resources.ChaptersView_EditionUnnamed, i + 1) : e.Title)
                + (e.Ordered ? string.Empty : " *")));
        }

        private static string CheckChapters(List<SourceEditionChapter> chapters, bool ordered, bool top)
        {
            if (chapters == null)
            {
                return null;
            }

            foreach (SourceEditionChapter chapter in chapters)
            {
                if (chapter.ExternalSegment)
                {
                    return Resources.PreserveEditions_Linked;
                }

                if (chapter.Commands)
                {
                    return Resources.PreserveEditions_Commands;
                }

                if (ordered && top && (chapter.End == null || chapter.End <= chapter.Start))
                {
                    return Resources.PreserveEditions_NoEnd;
                }

                string reason = CheckChapters(chapter.Chapters, ordered, false);
                if (reason != null)
                {
                    return reason;
                }
            }

            return null;
        }
    }
}
