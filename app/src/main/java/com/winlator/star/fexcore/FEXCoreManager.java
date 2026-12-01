package com.winlator.star.fexcore;

import com.winlator.star.R;

import android.content.Context;
import android.widget.ArrayAdapter;
import android.widget.Spinner;

import com.winlator.star.contents.ContentProfile;
import com.winlator.star.contents.ContentsManager;
import com.winlator.star.core.AppUtils;
import com.winlator.star.core.DefaultVersion;
import com.winlator.star.core.EnvVars;
import com.winlator.star.core.KeyValueSet;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.regex.Pattern;

public abstract class FEXCoreManager {
    public static void loadFEXCoreVersion(Context context, ContentsManager contentsManager, Spinner spinner, String fexcoreVersion) {
        String[] originalItems = context.getResources().getStringArray(R.array.fexcore_version_entries);
        List<String> itemList = new ArrayList<>(Arrays.asList(originalItems));
        for (ContentProfile profile : contentsManager.getProfiles(ContentProfile.ContentType.CONTENT_TYPE_FEXCORE)) {
            String entryName = ContentsManager.getEntryName(profile);
            int firstDashIndex = entryName.indexOf('-');
            itemList.add(entryName.substring(firstDashIndex + 1));
        }
        spinner.setAdapter(new ArrayAdapter<>(context, android.R.layout.simple_spinner_dropdown_item, itemList));
        AppUtils.setSpinnerSelectionFromValue(spinner, resolveVersion(context, contentsManager, fexcoreVersion));
    }

    // Bundled builds taken out of the APK (2508: VirusTotal/AhnLab flag on its libarm64ecfex.dll).
    private static final String[] REMOVED_BUNDLED = {"2508"};

    /**
     * The FEXCore version a container or game can actually use: a bundled one
     * (fexcore_version_entries), an installed component, or else {@link DefaultVersion#FEXCORE}.
     * A setting that names a removed bundled build moves to an installed component of the same
     * release when there is one (e.g. FEX-2508 from the download list), otherwise to the default.
     */
    public static String resolveVersion(Context context, ContentsManager contentsManager, String version) {
        if (version == null || version.isEmpty()) return DefaultVersion.FEXCORE;
        if (Arrays.asList(context.getResources().getStringArray(R.array.fexcore_version_entries)).contains(version))
            return version;
        if (contentsManager == null) return DefaultVersion.FEXCORE;
        if (contentsManager.getProfileByEntryName("fexcore-" + version) != null) return version;
        List<ContentProfile> installed = contentsManager.getProfiles(ContentProfile.ContentType.CONTENT_TYPE_FEXCORE);
        if (installed != null) {
            for (String removed : REMOVED_BUNDLED) {
                if (!removed.equals(version)) continue;
                Pattern sameRelease = Pattern.compile("(^|\\D)" + removed + "(\\D|$)");
                for (ContentProfile profile : installed) {
                    if (profile.verName != null && sameRelease.matcher(profile.verName).find()) {
                        String entryName = ContentsManager.getEntryName(profile);
                        return entryName.substring(entryName.indexOf('-') + 1);
                    }
                }
            }
        }
        return DefaultVersion.FEXCORE;
    }
}
