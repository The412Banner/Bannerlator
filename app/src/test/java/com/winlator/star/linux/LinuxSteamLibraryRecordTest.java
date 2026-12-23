package com.winlator.star.linux;

import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import org.junit.Rule;
import org.junit.Test;
import org.junit.rules.TemporaryFolder;

import java.io.File;
import java.nio.file.Files;

/** Jedi: Survivor, 2026-12-23: the client was sent to an empty folder and began the whole game again. */
public class LinuxSteamLibraryRecordTest {
    @Rule public TemporaryFolder tmp = new TemporaryFolder();

    @Test public void aGameStillLookingForItsFilesIsNotAdopted() {
        String waiting = "\"AppState\"\n{\n\t\"StateFlags\"\t\t\"1062\"\n}\n";
        assertTrue(LinuxSteamLibrary.isInstalled(waiting));
        assertTrue(LinuxSteamLibrary.filesMissing(waiting));
        assertFalse(LinuxSteamLibrary.filesMissing(waiting.replace("1062", "4")));
        assertFalse(LinuxSteamLibrary.filesMissing(waiting.replace("1062", "6")));
    }

    @Test public void aManifestNamingAnEmptyFolderIsRecognised() throws Exception {
        File game = tmp.newFolder("Jedi Survivor");
        Files.write(new File(game, "game.exe").toPath(), new byte[] {1});
        File other = tmp.newFolder("STAR WARS Jedi Survivor");
        File acf = tmp.newFile("appmanifest_1774580.acf");
        Files.write(acf.toPath(), "\t\"installdir\"\t\t\"STAR WARS Jedi Survivor\"\n".getBytes());
        assertTrue(LinuxSteamLibrary.namesNoFiles(acf, game));
        Files.write(new File(other, "game.exe").toPath(), new byte[] {1});
        assertFalse(LinuxSteamLibrary.namesNoFiles(acf, game));
        Files.write(acf.toPath(), "\t\"installdir\"\t\t\"Jedi Survivor\"\n".getBytes());
        assertFalse(LinuxSteamLibrary.namesNoFiles(acf, game));
    }
}
