package com.winlator.star.core

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class Vkd3dFeatureLevelTest {

    @Test fun autoMeansUnset() {
        assertTrue(Vkd3dFeatureLevel.isAuto(null))
        assertTrue(Vkd3dFeatureLevel.isAuto(""))
        assertTrue(Vkd3dFeatureLevel.isAuto(" "))
        assertTrue(Vkd3dFeatureLevel.isAuto("Auto"))
        assertTrue(Vkd3dFeatureLevel.isAuto("auto"))
        assertFalse(Vkd3dFeatureLevel.isAuto("12_0"))
        assertFalse(Vkd3dFeatureLevel.isAuto("12_1"))
    }

    @Test fun choicesStartWithAuto() {
        assertEquals("Auto", Vkd3dFeatureLevel.CHOICES[0])
        assertTrue(Vkd3dFeatureLevel.CHOICES.contains("12_1"))
        assertTrue(Vkd3dFeatureLevel.CHOICES.contains("12_0"))
    }

    @Test fun oldDefaultMovesToAuto() {
        assertEquals(
            "version=2.4.1,vkd3dVersion=3.2-0,vkd3dLevel=Auto,ddrawrapper=none",
            Vkd3dFeatureLevel.migrateConfig("version=2.4.1,vkd3dVersion=3.2-0,vkd3dLevel=12_1,ddrawrapper=none"),
        )
        assertEquals("vkd3dLevel=Auto,csmt=3", Vkd3dFeatureLevel.migrateConfig("vkd3dLevel=12_1,csmt=3"))
        assertEquals("csmt=3,vkd3dLevel=Auto", Vkd3dFeatureLevel.migrateConfig("csmt=3,vkd3dLevel=12_1"))
    }

    @Test fun otherLevelsAndKeysAreLeftAlone() {
        assertNull(Vkd3dFeatureLevel.migrateConfig("version=2.4.1,vkd3dLevel=12_0,csmt=3"))
        assertNull(Vkd3dFeatureLevel.migrateConfig("version=2.4.1,vkd3dLevel=12_2"))
        assertNull(Vkd3dFeatureLevel.migrateConfig("vkd3dLevel=12_10"))
        assertNull(Vkd3dFeatureLevel.migrateConfig("xvkd3dLevel=12_1"))
        assertNull(Vkd3dFeatureLevel.migrateConfig("vkd3dLevel=Auto"))
        assertNull(Vkd3dFeatureLevel.migrateConfig(""))
        assertNull(Vkd3dFeatureLevel.migrateConfig(null))
    }

    @Test fun gamesThatNeedAHigherLevel() {
        val ff7 = Vkd3dFeatureLevel.forGame("E:\\Games\\FF7R\\End\\Binaries\\Win64\\ff7rebirth_.exe", "")
        assertEquals("12_2", ff7!!.level)
        assertNull(ff7.shaderModel)
        assertEquals("12_2", Vkd3dFeatureLevel.forGame("D:\\Games\\FF7 Rebirth\\ff7rebirth.exe -dx12", "")!!.level)
        assertEquals("12_2", Vkd3dFeatureLevel.forGame("/storage/emulated/0/Games/Hades II/Ship/Hades2.exe", null)!!.level)
        val kcd2 = Vkd3dFeatureLevel.forGame("E:\\KCD2\\Bin\\Win64MasterMasterSteamPGO\\KingdomCome.exe", "1771300")
        assertEquals("12_2", kcd2!!.level)
        assertEquals("6_9", kcd2.shaderModel)
    }

    @Test fun otherGamesKeepTheDriverLevel() {
        assertNull(Vkd3dFeatureLevel.forGame("E:\\Winlator\\Games\\A Plague Tale Requiem\\APlagueTaleRequiem_x64.exe", "1182900"))
        assertNull(Vkd3dFeatureLevel.forGame("E:\\Games\\Hades\\x64\\Hades.exe", "1145360"))
        assertNull(Vkd3dFeatureLevel.forGame("E:\\KCD\\Bin\\Win64\\KingdomCome.exe", "379430"))
        assertNull(Vkd3dFeatureLevel.forGame("", ""))
        assertNull(Vkd3dFeatureLevel.forGame(null, null))
    }

    @Test fun shaderModelReplacedOnlyWhenDefault() {
        assertTrue(Vkd3dFeatureLevel.shaderModelIsDefault(null))
        assertTrue(Vkd3dFeatureLevel.shaderModelIsDefault(""))
        assertTrue(Vkd3dFeatureLevel.shaderModelIsDefault("6_6"))
        assertFalse(Vkd3dFeatureLevel.shaderModelIsDefault("6_5"))
        assertFalse(Vkd3dFeatureLevel.shaderModelIsDefault("6_9"))
    }
}
