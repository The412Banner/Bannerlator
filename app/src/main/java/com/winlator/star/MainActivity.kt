package com.winlator.star

import android.Manifest
import android.content.Intent
import android.content.pm.PackageManager
import android.graphics.Bitmap
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.os.Environment
import android.provider.Settings
import androidx.activity.compose.BackHandler
import androidx.activity.compose.setContent
import androidx.activity.result.contract.ActivityResultContracts
import androidx.core.splashscreen.SplashScreen.Companion.installSplashScreen
import androidx.appcompat.app.AppCompatActivity
import androidx.appcompat.app.AppCompatDelegate
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.calculateEndPadding
import androidx.compose.foundation.layout.calculateStartPadding
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.Image
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.background
import androidx.compose.ui.Alignment
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.AlertDialog
import com.winlator.star.ui.screens.OutlinedAlertDialog
import androidx.compose.material3.Divider
import androidx.compose.material3.Surface
import androidx.compose.material3.DrawerValue
import androidx.compose.material3.ModalNavigationDrawer
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.rememberDrawerState
import androidx.compose.runtime.Composable
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.platform.LocalLayoutDirection
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.compose.ui.window.Dialog
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import com.winlator.star.core.UpdateManager
import androidx.compose.runtime.rememberCoroutineScope
import com.winlator.star.ui.LocalTopBarActions
import com.winlator.star.ui.LocalTopBarOverlayInset
import com.winlator.star.ui.LocalTopBarTransparent
import com.winlator.star.ui.topBarActionsState
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.core.content.ContextCompat
import androidx.lifecycle.ViewModelProvider
import androidx.navigation.compose.currentBackStackEntryAsState
import androidx.navigation.compose.rememberNavController
import androidx.preference.PreferenceManager
import com.winlator.star.BuildConfig
import com.winlator.star.core.ImageUtils
import com.winlator.star.core.PreloaderDialog
import com.winlator.star.core.WineThemeManager
import com.winlator.star.core.WinFgDiag
import com.winlator.star.container.ContainerManager
import com.winlator.star.store.AmazonMainActivity
import com.winlator.star.store.EpicMainActivity
import com.winlator.star.store.GogMainActivity
import com.winlator.star.store.SteamMainActivity
import com.winlator.star.ui.AccountUiBus
import com.winlator.star.ui.AppDrawerContent
import com.winlator.star.ui.AppNavGraph
import com.winlator.star.ui.AppTopBar
import com.winlator.star.ui.DeckDialogBars
import com.winlator.star.ui.DeckDialogScaled
import com.winlator.star.ui.PreloaderOverlay
import com.winlator.star.ui.Screen
import com.winlator.star.ui.screens.SplashScreen
import com.winlator.star.ui.screens.SplashViewModel
import com.winlator.star.ui.theme.AppThemeState
import com.winlator.star.ui.theme.WinlatorTheme
import kotlinx.coroutines.launch
import java.io.File

class MainActivity : AppCompatActivity() {

    companion object {
        const val PERMISSION_WRITE_EXTERNAL_STORAGE_REQUEST_CODE: Byte = 1
        const val OPEN_FILE_REQUEST_CODE: Byte = 2
        const val OPEN_DIRECTORY_REQUEST_CODE: Byte = 4
        const val OPEN_IMAGE_REQUEST_CODE: Byte = 5

        /** String extra: a Screen route to open (e.g. Screen.Games.route). Used by
         *  the store activities' "Open Shortcuts" action to deep-link back here. */
        const val EXTRA_OPEN_SCREEN = "open_screen"
        @JvmField val CONTAINER_PATTERN_COMPRESSION_LEVEL: Byte = 9
        @JvmField var PACKAGE_NAME: String = ""
    }

    @JvmField val preloaderDialog: PreloaderDialog = PreloaderDialog(this)
    lateinit var containerManager: ContainerManager
        private set

    private val splashViewModel: SplashViewModel by lazy {
        ViewModelProvider(this)[SplashViewModel::class.java]
    }

    // Holds the OS cold-start splash on screen only until the Compose UI is about to draw its first
    // frame. Not held for the imagefs install — that has its own in-app SplashScreen surface.
    @Volatile
    private var contentReady = false

    /** This instance was the app icon landing on a task that already runs: closed at once in onCreate. */
    private var duplicateLaunch = false

    private val showAllFilesDialog = mutableStateOf(false)
    // Deck first-run due at this start (Deck style, never finished); cleared once the user finishes or skips it.
    private val deckOnboardingPending = mutableStateOf(false)
    private val showAboutDialog = mutableStateOf(false)

    // Route requested via EXTRA_OPEN_SCREEN on a relaunch (onNewIntent); consumed
    // by AppShell, which navigates to it and clears it.
    private val pendingRoute = mutableStateOf<String?>(null)

    // ---- Settings-side Controller Test (Input Controls screen) input fork ----
    // While the at-rest controller-test dialog is open in TEST mode a game controller's key/axis events
    // are forked into controllerTestController — a throwaway snapshot that only drives the visualizer —
    // and CONSUMED at the dispatch chokepoints so gamepad presses can't navigate the Compose UI. The
    // gate is read DIRECTLY from ControllerTestBus.active (a @Volatile set SYNCHRONOUSLY when the dialog
    // shows, via a SideEffect — not a late LaunchedEffect/callback), AND'd with !controllerTestPaused so
    // a background can't leave it latched. This is the fix for the "doesn't react + leaks until rotate"
    // bug: the very first press after opening is already gated on the immediate value.
    @Volatile private var controllerTestPaused = false
    private val controllerTestController = com.winlator.star.inputcontrols.ExternalController()
    private var controllerTestGuideDown = false
    private var lastControllerTestAxisLogMs = 0L

    private fun settingsTestArmed(): Boolean =
        com.winlator.star.ui.controllertest.ControllerTestBus.active && !controllerTestPaused
    private var controllerTestLastDeviceId = -1

    // Steam Controller support in the at-rest test dialog: SDL runs only while the dialog is open (and
    // the setting is on), feeding the same snapshot as an Android pad. A Steam Controller has no Android
    // gamepad device, so without this the test never sees it.
    private var settingsSteamBackend: com.winlator.star.inputcontrols.SteamControllerBackend? = null
    private var settingsSteamPads = 0

    private val openImageLauncher = registerForActivityResult(
        ActivityResultContracts.StartActivityForResult()
    ) { result ->
        if (result.resultCode == RESULT_OK) {
            val bitmap = result.data?.data?.let {
                ImageUtils.getBitmapFromUri(this, it, 1280)
            } ?: return@registerForActivityResult
            val file = WineThemeManager.getUserWallpaperFile(this)
            ImageUtils.save(bitmap, file, Bitmap.CompressFormat.PNG, 100)
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        AppCompatDelegate.setCompatVectorFromResourcesEnabled(true)
        // Wire the AndroidX cold-start splash BEFORE super.onCreate so the OS splash bridges the gap
        // to our first Compose frame; hold it only until the UI is ready to draw (set just below).
        val splashScreen = installSplashScreen()
        super.onCreate(savedInstanceState)
        // The app icon on a task this app started another way (a game's home-screen icon, the installer's Open,
        // adb) makes Android put another MainActivity on top of it, which opens on Home and keeps the old one
        // underneath. Close that one: the task then shows as it was left.
        if (savedInstanceState == null && !isTaskRoot &&
            intent?.action == Intent.ACTION_MAIN && intent?.hasCategory(Intent.CATEGORY_LAUNCHER) == true
        ) {
            duplicateLaunch = true
            finish()
            return
        }
        splashScreen.setKeepOnScreenCondition { !contentReady }

        PACKAGE_NAME = applicationContext.packageName
        AppThemeState.init(this)
        // Apply the user's App-orientation preference to THIS app-UI activity only (the game's
        // XServerDisplayActivity manages its own orientation and is unaffected).
        com.winlator.star.core.AppOrientation.apply(this)

        val prefs = PreferenceManager.getDefaultSharedPreferences(this)

        val winlatorDir = File(SettingsFragment.DEFAULT_WINLATOR_PATH)
        if (!winlatorDir.exists()) winlatorDir.mkdirs()

        containerManager = ContainerManager(this)

        val selectedMenuItemId = intent.getIntExtra("selected_menu_item_id", 0)
        val startRoute = validRouteOrNull(intent.getStringExtra(EXTRA_OPEN_SCREEN))
            ?: menuItemIdToRoute(selectedMenuItemId)
            ?: when {
                prefs.getBoolean("enable_big_picture_mode", false) -> Screen.BigPicture.route
                prefs.getString("default_landing_screen", "games") == "containers" -> Screen.Containers.route
                // Lab: "Library" (stored as "games") opens the Library page; "Home" or never set, the Home page.
                AppThemeState.uiStyle.value == AppThemeState.UI_STYLE_DECK && AppThemeState.simpleLook &&
                    prefs.getString("default_landing_screen", null) == "games" -> com.winlator.star.ui.simple.LabRoutes.LIBRARY
                else -> Screen.Games.route
            }

        val willInstall = splashViewModel.installIfNeeded(this)
        // The Deck first-run is for new installs only: an app that already has its base system skips it (Tools can still re-run it).
        deckOnboardingPending.value = willInstall && com.winlator.star.ui.deck.deckSetupPending(this)
        // The Deck first-run asks for these itself (steps 2 and 3), so they are not fired at it here.
        if (!willInstall && !deckOnboardingPending.value) {
            // Already installed — request permissions immediately
            requestAppPermissions()
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R && !Environment.isExternalStorageManager()) {
                showAllFilesDialog.value = true
            }
            if (Build.VERSION.SDK_INT >= 33 &&
                ContextCompat.checkSelfPermission(this, Manifest.permission.POST_NOTIFICATIONS)
                != PackageManager.PERMISSION_GRANTED
            ) {
                requestPermissions(arrayOf(Manifest.permission.POST_NOTIFICATIONS), 0)
            }
        }
        // If willInstall == true: permissions are requested after user taps Proceed

        // A game started from the Steam screen was closed: go back to the Steam screen once.
        if (savedInstanceState == null && prefs.getBoolean(com.winlator.star.steamclient.SteamClientActivity.PREF_RETURN, false)) {
            prefs.edit().remove(com.winlator.star.steamclient.SteamClientActivity.PREF_RETURN).apply()
            if (!willInstall) launchStore(Screen.SteamClient)
        }
        // First-run/install decision is made; let the OS splash hand off to the Compose UI.
        contentReady = true
        // The start-up sound, once per app start (not on rotation or coming back to the screen).
        if (savedInstanceState == null) com.winlator.star.sound.UiSounds.startup()

        // Settings-side Controller Test: the Input Controls screen's test dialog arms/disarms the input
        // fork through this bus (so this Activity consumes gamepad events instead of navigating the UI),
        // and asks us to natively rumble the live pad for "Identify".
        // The gate itself is ControllerTestBus.active (read directly in dispatch). This callback only
        // clears the throwaway controller's stale state when the dialog opens, and drops the snapshot
        // when it closes.
        com.winlator.star.ui.controllertest.ControllerTestBus.onActiveChanged =
            com.winlator.star.ui.controllertest.ControllerTestBus.ActiveCallback { active ->
                if (active) {
                    controllerTestController.state.reset()
                    controllerTestController.remappedState.reset()
                    controllerTestGuideDown = false
                    startSettingsSteamController()
                } else {
                    stopSettingsSteamController()
                    com.winlator.star.ui.controllertest.ControllerTestBus.setSnapshot(null)
                }
            }
        com.winlator.star.ui.controllertest.ControllerTestBus.onIdentify =
            Runnable { settingsControllerIdentify() }

        setContent {
            WinlatorTheme {
                val isInstalling by splashViewModel.isInstalling.collectAsState()
                val installProgress by splashViewModel.progress.collectAsState()
                val showProceed by splashViewModel.showProceed.collectAsState()

                Box(modifier = Modifier.fillMaxSize()) {
                    AppShell(
                        startRoute = startRoute,
                        pendingRoute = pendingRoute.value,
                        onPendingRouteConsumed = { pendingRoute.value = null },
                        showAllFilesDialog = showAllFilesDialog.value,
                        showAboutDialog = showAboutDialog.value,
                        onDismissAllFilesDialog = { showAllFilesDialog.value = false },
                        onConfirmAllFilesDialog = {
                            showAllFilesDialog.value = false
                            val intent = Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION)
                            intent.data = Uri.parse("package:$packageName")
                            startActivity(intent)
                        },
                        onDismissAboutDialog = { showAboutDialog.value = false },
                        onAboutRequested = { showAboutDialog.value = true },
                        onLaunchStore = { screen -> launchStore(screen) },
                    )

                    // Resume a mid-flight component installer (Phase 3b) after the app restarts.
                    // On completion/discard it routes back to Games (via pendingRoute, same one-shot
                    // channel the store deep-link uses) so the user isn't stranded on the resume dialog.
                    com.winlator.star.ui.screens.ComponentInstallResume(
                        onNavigateToGames = { pendingRoute.value = Screen.Games.route },
                    )

                    // Which drivers of a zip that holds several (DroidDeck's Android + Linux) to install.
                    com.winlator.star.ui.DriverPartsPromptHost()

                    // The Deck first-run covers the app (and owns the install screen as its step 5) while it is due or re-run from Tools.
                    val uiStyle by AppThemeState.uiStyle.collectAsState()
                    val showDeckOnboarding = uiStyle == AppThemeState.UI_STYLE_DECK &&
                        (deckOnboardingPending.value || com.winlator.star.ui.deck.DeckSetup.rerun.value)
                    if (showDeckOnboarding) {
                        com.winlator.star.ui.deck.DeckOnboarding(
                            installing = isInstalling,
                            installProgress = installProgress,
                            installDone = showProceed,
                            onInstallContinue = { splashViewModel.dismissSplash() },
                            onLaunchStore = { screen -> launchStore(screen) },
                            onFinish = { addGame ->
                                deckOnboardingPending.value = false
                                com.winlator.star.ui.deck.DeckSetup.rerun.value = false
                                if (addGame) {
                                    com.winlator.star.ui.screens.GamesScreenRequests.pending =
                                        com.winlator.star.ui.screens.GamesScreenRequests.Request(com.winlator.star.ui.screens.GameMenuAction.ADD_GAME)
                                    pendingRoute.value = Screen.Games.route
                                }
                            },
                        )
                    } else if (isInstalling) {
                        SplashScreen(
                            progress = installProgress,
                            showProceed = showProceed,
                            onProceed = {
                                splashViewModel.dismissSplash()
                                requestAppPermissions()
                                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R &&
                                    !Environment.isExternalStorageManager()
                                ) {
                                    showAllFilesDialog.value = true
                                }
                                if (Build.VERSION.SDK_INT >= 33 &&
                                    ContextCompat.checkSelfPermission(
                                        this@MainActivity,
                                        Manifest.permission.POST_NOTIFICATIONS
                                    ) != PackageManager.PERMISSION_GRANTED
                                ) {
                                    requestPermissions(
                                        arrayOf(Manifest.permission.POST_NOTIFICATIONS), 0
                                    )
                                }
                            },
                        )
                    }

                    // Compose-based preloader overlay — replaces XML PreloaderDialog
                    PreloaderOverlay()
                }
            }
        }
    }

    private fun launchStore(screen: Screen) {
        val cls = when (screen) {
            Screen.Gog    -> GogMainActivity::class.java
            Screen.Epic   -> EpicMainActivity::class.java
            Screen.Amazon -> AmazonMainActivity::class.java
            Screen.Xbox   -> com.winlator.star.store.xbox.XboxMainActivity::class.java
            Screen.Steam  -> SteamMainActivity::class.java
            Screen.SteamClient -> com.winlator.star.steamclient.SteamClientActivity::class.java
            else          -> return
        }
        // The Steam screen may still be open behind this one (its bubble's "back to the app"): bring it forward.
        val intent = Intent(this, cls)
        if (screen == Screen.SteamClient) intent.addFlags(Intent.FLAG_ACTIVITY_REORDER_TO_FRONT)
        startActivity(intent)
    }

    override fun onRequestPermissionsResult(
        requestCode: Int,
        permissions: Array<String>,
        grantResults: IntArray,
    ) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults)
        // Install runs independently now; nothing to do after storage permission result.
    }

    private fun requestAppPermissions() {
        val hasWrite = ContextCompat.checkSelfPermission(this, Manifest.permission.WRITE_EXTERNAL_STORAGE) == PackageManager.PERMISSION_GRANTED
        val hasRead = ContextCompat.checkSelfPermission(this, Manifest.permission.READ_EXTERNAL_STORAGE) == PackageManager.PERMISSION_GRANTED
        val storageReady = hasWrite && hasRead || Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU
        if (storageReady) return  // Already granted; install was already started separately.

        requestPermissions(
            arrayOf(Manifest.permission.WRITE_EXTERNAL_STORAGE, Manifest.permission.READ_EXTERNAL_STORAGE),
            PERMISSION_WRITE_EXTERNAL_STORAGE_REQUEST_CODE.toInt(),
        )
    }

    /** Called by DownloadProgressDialog after a download to re-request permissions if needed. */
    fun doPermissionsFlow() {
        requestAppPermissions()
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R && !android.os.Environment.isExternalStorageManager()) {
            showAllFilesDialog.value = true
        }
    }


    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        setIntent(intent)
        // Deep-link from the store activities (CLEAR_TOP|SINGLE_TOP relaunch).
        validRouteOrNull(intent.getStringExtra(EXTRA_OPEN_SCREEN))?.let {
            pendingRoute.value = it
        }
    }

    override fun onDestroy() {
        // A closed duplicate set nothing up; the capture and the controller belong to the instance under it.
        if (duplicateLaunch) {
            super.onDestroy()
            return
        }
        // Kill any armed win-fg diagnostic-log capture (logcat subprocess) so it can't outlive the app.
        // The game (XServerDisplayActivity) shares this process, so a mid-play capture survives until here.
        WinFgDiag.stopDiagLog(this)
        stopSettingsSteamController()
        super.onDestroy()
    }

    private fun startSettingsSteamController() {
        if (settingsSteamBackend != null) return
        if (!com.winlator.star.ui.components.GlobalControllerPrefs.isSteamControllerEnabled(this)) return
        val backend = com.winlator.star.inputcontrols.SteamControllerBackend(
            this, com.winlator.star.inputcontrols.SteamControllerBackend.TRACKPAD_MOUSE_OFF,
            com.winlator.star.ui.components.GlobalControllerPrefs.getSteamPaddleBindings(this),
            object : com.winlator.star.inputcontrols.SteamControllerBackend.Listener {
                override fun onSteamPadConnected(pad: com.winlator.star.inputcontrols.ExternalController) {
                    settingsSteamPads++
                }

                override fun onSteamPadDisconnected(pad: com.winlator.star.inputcontrols.ExternalController) {
                    settingsSteamPads = (settingsSteamPads - 1).coerceAtLeast(0)
                }

                override fun onSteamPadState(
                    pad: com.winlator.star.inputcontrols.ExternalController,
                    guideDown: Boolean,
                    quickAccessDown: Boolean,
                    pressedKeyCodes: IntArray,
                ) {
                    if (!settingsTestArmed()) return
                    controllerTestController.state.copy(pad.state)
                    controllerTestGuideDown = guideDown
                    controllerTestLastDeviceId = pad.deviceId
                    val st = controllerTestController.state
                    com.winlator.star.ui.controllertest.ControllerTestBus.setSnapshot(
                        com.winlator.star.ui.controllertest.ControllerTestSnapshot(
                            st.buttons.toInt() and 0xFFFF,
                            st.dpad[0], st.dpad[1], st.dpad[2], st.dpad[3],
                            st.thumbLX, st.thumbLY, st.thumbRX, st.thumbRY,
                            st.triggerL, st.triggerR,
                            guideDown,
                            pad.deviceId,
                            pad.name ?: "Steam Controller",
                            com.winlator.star.ui.controllertest.PadArt.STEAM.ordinal,
                            -1,
                            true,
                            quickAccessDown
                        )
                    )
                }

                override fun onSteamPadBinding(binding: com.winlator.star.inputcontrols.Binding, down: Boolean) {}
                override fun onSteamPadMouseMove(dx: Int, dy: Int) {}
                override fun onSteamPadMouseButton(secondary: Boolean, down: Boolean) {}
            }
        )
        if (backend.start()) settingsSteamBackend = backend
    }

    private fun stopSettingsSteamController() {
        val backend = settingsSteamBackend ?: return
        settingsSteamBackend = null
        settingsSteamPads = 0
        backend.stop()
    }

    /** While SDL owns a Steam Controller in the test dialog, whatever Android still reports for it (its
     *  keyboard/mouse mode) is the same pad: consume it so it can't navigate the UI or feed the fork. */
    private fun isSettingsSteamShadowEvent(device: android.view.InputDevice?): Boolean =
        settingsSteamBackend != null && settingsSteamPads > 0 &&
            device?.vendorId == com.winlator.star.inputcontrols.SteamControllerBackend.VALVE_VENDOR_ID

    override fun onPause() {
        super.onPause()
        // Pause (not clear) the fork across a background; the bus flag stays set by the open dialog so
        // onResume re-arms without needing the dialog to recompose.
        controllerTestPaused = true
    }

    override fun onStop() {
        super.onStop()
        controllerTestPaused = true
    }

    override fun onResume() {
        super.onResume()
        controllerTestPaused = false
        // A game may still be playing on the TV. Tapping the launcher brings THIS task forward — the
        // companion screen is in a task of its own, deliberately, so the system has no reason to prefer
        // it — and the user was left looking at the games list with nothing to say a session was live.
        // Hand the screen over to the companion, which is where "Send input back to the TV" and "End the
        // game" are, and which sends the controller back to the TV as it comes up.
        //
        // The companion answers for itself whether there is anything to come back to, from the state the
        // SESSION maintains: no live TV session and this is a no-op, so an ordinary handheld session (or
        // no session at all) lands exactly where it always did. Nothing here reaches the session on the
        // TV: the game keeps playing, untouched, whichever way this goes.
        com.winlator.star.display.TvCompanionActivity.resumeForLiveSession(this)
    }

    // ---- Settings-side Controller Test input fork ----
    // Gate = ControllerTestBus.active (armed SYNCHRONOUSLY by the dialog's SideEffect) AND not paused.
    // When CLOSED both overrides just call super. When OPEN in TEST mode, a game-controller event drives
    // ONLY the throwaway visualizer snapshot and is CONSUMED so it can't navigate the app UI.

    override fun dispatchGenericMotionEvent(event: android.view.MotionEvent): Boolean {
        if (isSettingsSteamShadowEvent(event.device)) return true
        if (settingsTestArmed() && isControllerTestMotionEvent(event)) {
            controllerTestFeedMotionEvent(event)
            return true
        }
        // Analog-only L2/R2 become the Deck shell's trigger presses; the event still goes on to the view tree.
        com.winlator.star.ui.deck.DeckInput.onMotion(event)
        return super.dispatchGenericMotionEvent(event)
    }

    // The menu-button picker takes the next press of any key but volume. The screen's own Back
    // (nav bar, gesture) cancels it; a Back key on a pad is a candidate like any other button.
    private var menuCaptureDownKey = 0

    private fun menuButtonCapture(event: android.view.KeyEvent): Boolean {
        val listener = com.winlator.star.ui.components.MenuButtonCaptureBus.listener ?: run {
            menuCaptureDownKey = 0
            return false
        }
        val kc = event.keyCode
        if (kc == android.view.KeyEvent.KEYCODE_VOLUME_UP || kc == android.view.KeyEvent.KEYCODE_VOLUME_DOWN
            || kc == android.view.KeyEvent.KEYCODE_VOLUME_MUTE || kc == android.view.KeyEvent.KEYCODE_POWER) return false
        // B is never the menu button: it is swallowed and the picker keeps waiting.
        if (kc == android.view.KeyEvent.KEYCODE_BUTTON_B) return true
        val screenBack = kc == android.view.KeyEvent.KEYCODE_BACK &&
            !com.winlator.star.inputcontrols.ExternalController.isGameController(event.device)
        if (event.action == android.view.KeyEvent.ACTION_DOWN) {
            if (event.repeatCount == 0) menuCaptureDownKey = kc
        } else if (event.action == android.view.KeyEvent.ACTION_UP && kc == menuCaptureDownKey) {
            // Taken on release, so the dialog closing can't hand a lone release to the screen behind it.
            menuCaptureDownKey = 0
            listener(if (screenBack) -1 else kc)
        }
        return true
    }

    override fun dispatchKeyEvent(event: android.view.KeyEvent): Boolean {
        if (isSettingsSteamShadowEvent(event.device)) return true
        if (menuButtonCapture(event)) return true
        if (settingsTestArmed() &&
            com.winlator.star.inputcontrols.ExternalController.isGameController(event.device)) {
            controllerTestFeedKeyEvent(event)
            return true
        }
        // Deck shell controller shortcuts (L1/R1 tabs, B back, X/Start options, Y search) get only keys the view tree left unhandled.
        // The handler is null unless the Deck shell is on screen.
        val handled = super.dispatchKeyEvent(event) ||
            (com.winlator.star.ui.deck.DeckInput.handler?.invoke(event) ?: false)
        com.winlator.star.sound.UiSounds.key(event, handled)
        return handled
    }

    private fun isControllerTestMotionEvent(event: android.view.MotionEvent): Boolean {
        val src = event.source
        val joystickish =
            (src and android.view.InputDevice.SOURCE_JOYSTICK) == android.view.InputDevice.SOURCE_JOYSTICK ||
            (src and android.view.InputDevice.SOURCE_GAMEPAD) == android.view.InputDevice.SOURCE_GAMEPAD
        return joystickish && com.winlator.star.inputcontrols.ExternalController.isGameController(event.device)
    }

    private fun controllerTestFeedMotionEvent(event: android.view.MotionEvent) {
        if (com.winlator.star.inputcontrols.ExternalController.isJoystickDevice(event)) {
            val now = android.os.SystemClock.uptimeMillis()
            if (now - lastControllerTestAxisLogMs > 1000L) {
                lastControllerTestAxisLogMs = now
                android.util.Log.d(
                    "ControllerTest",
                    "settings axis dispatch reached src=" + event.source + " dev=" + event.deviceId
                )
            }
        }
        controllerTestController.updateStateFromMotionEvent(event)
        controllerTestPublishSnapshot(event.device)
    }

    private fun controllerTestFeedKeyEvent(event: android.view.KeyEvent) {
        if (event.repeatCount == 0) controllerTestController.updateStateFromKeyEvent(event)
        val kc = event.keyCode
        if (kc == android.view.KeyEvent.KEYCODE_BUTTON_MODE || kc == android.view.KeyEvent.KEYCODE_HOME) {
            controllerTestGuideDown = event.action == android.view.KeyEvent.ACTION_DOWN
        }
        controllerTestPublishSnapshot(event.device)
    }

    private fun controllerTestPublishSnapshot(device: android.view.InputDevice?) {
        val st = controllerTestController.state
        var battery = -1
        if (device != null && Build.VERSION.SDK_INT >= 29) {
            try {
                val bs = device.batteryState
                if (bs != null && bs.isPresent) {
                    val cap = bs.capacity
                    if (cap >= 0f) battery = Math.round(cap * 100f)
                }
            } catch (_: Throwable) { }
        }
        var hasVibrator = false
        if (device != null) {
            val vib = device.vibrator
            hasVibrator = vib != null && vib.hasVibrator()
        }
        controllerTestLastDeviceId = device?.id ?: -1
        com.winlator.star.ui.controllertest.ControllerTestBus.setSnapshot(
            com.winlator.star.ui.controllertest.ControllerTestSnapshot(
                st.buttons.toInt() and 0xFFFF,
                st.dpad[0], st.dpad[1], st.dpad[2], st.dpad[3],
                st.thumbLX, st.thumbLY, st.thumbRX, st.thumbRY,
                st.triggerL, st.triggerR,
                controllerTestGuideDown,
                device?.id ?: -1,
                device?.name ?: "",
                com.winlator.star.ui.controllertest.classifyPadArt(device).ordinal,
                battery,
                hasVibrator
            )
        )
    }

    /** Native "Identify" — rumble the last pad the visualizer saw, via VibratorManager (independent
     *  motors, API 31+) or the single vibrator otherwise. No game / WinHandler here. */
    private fun settingsControllerIdentify() {
        val id = controllerTestLastDeviceId
        // Steam Controller (SDL, synthetic deviceId): rumble through SDL.
        if (id <= com.winlator.star.inputcontrols.SteamControllerBackend.DEVICE_ID_BASE) {
            settingsSteamBackend?.rumble(id, 48000, 32000, 420)
            return
        }
        if (id < 0) return
        val device = android.view.InputDevice.getDevice(id) ?: return
        try {
            if (Build.VERSION.SDK_INT >= 31) {
                val vm = device.vibratorManager
                val ids = vm?.vibratorIds
                if (vm != null && ids != null && ids.isNotEmpty()) {
                    val combo = android.os.CombinedVibration.startParallel()
                    for (vid in ids) combo.addVibrator(vid, android.os.VibrationEffect.createOneShot(420L, 200))
                    vm.vibrate(combo.combine())
                    return
                }
            }
            val v = device.vibrator
            if (v != null && v.hasVibrator()) {
                v.vibrate(android.os.VibrationEffect.createOneShot(420L, 200))
            }
        } catch (_: Throwable) { }
    }

    /** Only accepts known drawer routes so a bad extra can't crash navigation. */
    private fun validRouteOrNull(route: String?): String? =
        route?.takeIf { r -> Screen.drawerItems.any { it.route == r } }

    private fun menuItemIdToRoute(itemId: Int): String? = when (itemId) {
        R.id.main_menu_containers -> Screen.Containers.route
        R.id.main_menu_shortcuts  -> Screen.Games.route
        R.id.main_menu_contents   -> Screen.Contents.route
        R.id.main_menu_input_controls -> Screen.InputControls.route
        R.id.main_menu_adrenotools_gpu_drivers -> Screen.AdrenoTools.route
        R.id.main_menu_settings   -> Screen.Settings.route
        else -> null
    }
}

// Picks the shell from Appearance → Interface style.
// Classic is the drawer + top bar below, untouched; Deck is the console-style tab shell (ui/deck).
// Switching applies live by recomposing into the other shell.
// Switching to Deck in a session that started in Classic lands on Settings → Appearance.
@Composable
private fun AppShell(
    startRoute: String,
    pendingRoute: String?,
    onPendingRouteConsumed: () -> Unit,
    showAllFilesDialog: Boolean,
    showAboutDialog: Boolean,
    onDismissAllFilesDialog: () -> Unit,
    onConfirmAllFilesDialog: () -> Unit,
    onDismissAboutDialog: () -> Unit,
    onAboutRequested: () -> Unit,
    onLaunchStore: (Screen) -> Unit,
) {
    val uiStyle by AppThemeState.uiStyle.collectAsState()
    val launchStyle = remember { uiStyle }
    if (uiStyle == AppThemeState.UI_STYLE_DECK) {
        com.winlator.star.ui.deck.DeckShell(
            startRoute = if (launchStyle != uiStyle) Screen.Appearance.route else startRoute,
            pendingRoute = pendingRoute,
            onPendingRouteConsumed = onPendingRouteConsumed,
            onAbout = onAboutRequested,
            onLaunchStore = onLaunchStore,
        )
        // Outside the shell, so they take the Deck theme and size here.
        com.winlator.star.ui.deck.DeckTheme {
            if (showAllFilesDialog) {
                AllFilesAccessDialog(
                    onConfirm = onConfirmAllFilesDialog,
                    onDismiss = onDismissAllFilesDialog,
                )
            }
            if (showAboutDialog) {
                // Lab draws its own About box (same content).
                if (AppThemeState.simpleLook) com.winlator.star.ui.simple.LabAboutDialog(onDismiss = onDismissAboutDialog)
                else AboutDialog(onDismiss = onDismissAboutDialog)
            }
        }
    } else {
        ClassicAppShell(
            // Lab's own start page has no Classic screen (the style was changed since launch): the games list.
            startRoute = if (startRoute.startsWith("lab_")) Screen.Games.route else startRoute,
            pendingRoute = pendingRoute,
            onPendingRouteConsumed = onPendingRouteConsumed,
            showAllFilesDialog = showAllFilesDialog,
            showAboutDialog = showAboutDialog,
            onDismissAllFilesDialog = onDismissAllFilesDialog,
            onConfirmAllFilesDialog = onConfirmAllFilesDialog,
            onDismissAboutDialog = onDismissAboutDialog,
            onAboutRequested = onAboutRequested,
            onLaunchStore = onLaunchStore,
        )
    }
}

@Composable
private fun ClassicAppShell(
    startRoute: String,
    pendingRoute: String?,
    onPendingRouteConsumed: () -> Unit,
    showAllFilesDialog: Boolean,
    showAboutDialog: Boolean,
    onDismissAllFilesDialog: () -> Unit,
    onConfirmAllFilesDialog: () -> Unit,
    onDismissAboutDialog: () -> Unit,
    onAboutRequested: () -> Unit,
    onLaunchStore: (Screen) -> Unit,
) {
    val navController = rememberNavController()
    val drawerState = rememberDrawerState(DrawerValue.Closed)
    com.winlator.star.sound.MenuSound(drawerState.targetValue == DrawerValue.Open)
    val scope = rememberCoroutineScope()
    val context = LocalContext.current
    val topBarActionsState = remember { topBarActionsState() }
    val topBarTransparentState = remember { mutableStateOf(false) }

    val backstackEntry by navController.currentBackStackEntryAsState()
    val currentRoute = backstackEntry?.destination?.route ?: startRoute

    // Big Picture is a full-bleed couch/TV launcher: no top bar, no drawer gestures, no scaffold
    // content padding (it draws its own immersive layout).
    // Big Picture now renders the landscape "games wall", which draws its OWN rail header + nav rail +
    // footer, so it gets the chrome-free full-bleed treatment. The Games route is the normal phone-grid
    // library again (top bar + drawer), so it is NOT full-bleed.
    val isBigPicture = currentRoute == Screen.BigPicture.route
    val isFullBleed = isBigPicture

    // In-app update pill: slides in from the right edge when a newer release exists, notify is on,
    // and the user has not dismissed this version during this session. View slides it out, then the
    // highlights dialog opens; Update now there (or in Settings / About) runs the download card.
    var pillUpdate by remember { mutableStateOf<UpdateManager.UpdateInfo?>(null) }
    var pillVisible by remember { mutableStateOf(false) }
    var highlightsFor by remember { mutableStateOf<UpdateManager.UpdateInfo?>(null) }
    LaunchedEffect(Unit) {
        UpdateManager.check(context) { info ->
            (context as? MainActivity)?.runOnUiThread {
                if (info != null && info.isNewer &&
                    UpdateManager.isNotifyEnabled(context) &&
                    info.versionCode != UpdateManager.dismissedThisSession
                ) {
                    pillUpdate = info
                    pillVisible = true
                }
            }
        }
    }

    // Navigate to a route requested by a relaunch intent (store "Open Shortcuts").
    LaunchedEffect(pendingRoute) {
        if (pendingRoute != null) {
            navController.navigate(pendingRoute) {
                popUpTo(navController.graph.startDestinationId) { saveState = true }
                launchSingleTop = true
                restoreState = true
            }
            onPendingRouteConsumed()
        }
    }

    // Clear top bar actions on navigation so stale actions from a previous screen don't persist.
    // Screens that need actions re-set them via SideEffect on each recomposition.
    // Also re-read the optional signed-in account so the ☰→avatar swap / drawer header reflect a login
    // or logout that happened on the screen we're returning from.
    LaunchedEffect(currentRoute) {
        topBarActionsState.value = {}
        AccountUiBus.refresh(context)
    }
    // Reactive mirror of the signed-in account (null = logged out / anonymous UX unchanged).
    val account = AccountUiBus.account

    val screenTitle = when {
        currentRoute.startsWith("container_detail") -> {
            val id = backstackEntry?.arguments?.getInt("id") ?: -1
            when {
                id == com.winlator.star.ui.screens.ContainerDetailViewModel.EDIT_DEFAULTS_ID ->
                    context.getString(R.string.new_container_defaults)
                id > 0 -> context.getString(R.string.edit_container)
                else -> context.getString(R.string.new_container)
            }
        }
        else -> Screen.drawerItems.firstOrNull { it.route == currentRoute }?.label ?: "Winlator"
    }

    // The Games tab's XMB view asks for a see-through top bar; the screen is then laid out under the
    // bar so its backdrop runs to the top. Games route only. (The update pill floats over the screen
    // content, so unlike the old banner it never has to switch this off.)
    val barOverlay = currentRoute == Screen.Games.route && topBarTransparentState.value && !isFullBleed

    CompositionLocalProvider(LocalTopBarActions provides topBarActionsState, LocalTopBarTransparent provides topBarTransparentState) {
    ModalNavigationDrawer(
        drawerState = drawerState,
        // Swipe-to-open stays off on the container editor and full-bleed screens, but an open menu
        // always closes: gesturesEnabled = false also turned off the tap beside the menu.
        gesturesEnabled = drawerState.isOpen || (!currentRoute.startsWith("container_detail") && !isFullBleed),
        drawerContent = {
            // Back closes an open menu. Composed only while it is open, so it is registered after the
            // screen's own Back (the container editor's unsaved-changes prompt) and comes first.
            if (drawerState.isOpen) BackHandler { scope.launch { drawerState.close() } }
            AppDrawerContent(
                currentRoute = currentRoute,
                account = account,
                onNavigate = { screen ->
                    scope.launch { drawerState.close() }
                    navController.navigate(screen.route) {
                        popUpTo(navController.graph.startDestinationId) { saveState = true }
                        launchSingleTop = true
                        restoreState = true
                    }
                },
                onLaunchStore = { screen ->
                    scope.launch { drawerState.close() }
                    onLaunchStore(screen)
                },
                onAbout = {
                    scope.launch { drawerState.close() }
                    onAboutRequested()
                },
                // The My-account sheet lives on the Shortcuts screen; land there, then ask it to open.
                onMyAccount = {
                    scope.launch { drawerState.close() }
                    navController.navigate(Screen.Games.route) {
                        popUpTo(navController.graph.startDestinationId) { saveState = true }
                        launchSingleTop = true
                        restoreState = true
                    }
                    AccountUiBus.requestMyAccount()
                },
            )
        },
    ) {
        Scaffold(
            modifier = Modifier.fillMaxSize(),
            topBar = {
                if (!isFullBleed) {
                    AppTopBar(
                        title = screenTitle,
                        showBack = false,
                        // Signed-in + has a picture → the ☰ becomes their avatar (still opens the drawer).
                        // Versioned URL so a live picture change refreshes the swap in lockstep with the drawer.
                        avatarUrl = account?.displayAvatarUrl,
                        onNavClick = {
                            scope.launch {
                                if (drawerState.isOpen) drawerState.close() else drawerState.open()
                            }
                        },
                        // Steam connection status pill, right after the "Games" title (Games screen only).
                        // Self-gates to signed-in users; tap when offline to retry. See SteamConnectionPill.
                        titleTrailing = if (currentRoute == Screen.Games.route) {
                            { com.winlator.star.store.SteamConnectionPill() }
                        } else null,
                        transparent = barOverlay,
                        actions = topBarActionsState.value,
                    )
                }
            },
        ) { innerPadding ->
            val layoutDir = LocalLayoutDirection.current
            val contentPadding = when {
                isFullBleed -> PaddingValues(0.dp)
                // Drawn under the see-through bar: every inset except the top.
                barOverlay -> PaddingValues(
                    start = innerPadding.calculateStartPadding(layoutDir),
                    end = innerPadding.calculateEndPadding(layoutDir),
                    bottom = innerPadding.calculateBottomPadding(),
                )
                else -> innerPadding
            }
            CompositionLocalProvider(LocalTopBarOverlayInset provides if (barOverlay) innerPadding.calculateTopPadding() else 0.dp) {
            Box(modifier = Modifier.padding(contentPadding)) {
            Column(modifier = Modifier.fillMaxSize()) {
                AppNavGraph(
                    navController = navController,
                    startRoute = startRoute,
                    modifier = Modifier.weight(1f),
                )
                // App-wide minimized progress pill for a running archive unpack. Renders nothing when
                // idle; sits below the nav content so it floats over every screen. Hidden in Big
                // Picture (fullscreen) mode.
                if (!isFullBleed) {
                    com.winlator.star.ui.UnpackProgressPill()
                }
            }
            // Update pill: floats top-end over the screen content, 30dp under the top bar, 10dp
            // short of the edge it slid in from. Hidden in Big Picture like the rest of the chrome.
            val upd = pillUpdate
            if (upd != null && !isFullBleed) {
                com.winlator.star.ui.UpdatePill(
                    info = upd,
                    visible = pillVisible,
                    onDismiss = {
                        pillVisible = false
                        UpdateManager.dismissedThisSession = upd.versionCode
                    },
                    onView = {
                        pillVisible = false
                        UpdateManager.dismissedThisSession = upd.versionCode
                        scope.launch {
                            kotlinx.coroutines.delay(com.winlator.star.ui.UPDATE_PILL_EXIT_MS)
                            highlightsFor = upd
                        }
                    },
                    modifier = Modifier.align(Alignment.TopEnd).padding(top = 30.dp, end = 10.dp),
                )
            }
            } // end Box
            } // end LocalTopBarOverlayInset
        }
    }
    } // end CompositionLocalProvider

    if (showAllFilesDialog) {
        AllFilesAccessDialog(
            onConfirm = onConfirmAllFilesDialog,
            onDismiss = onDismissAllFilesDialog,
        )
    }

    if (showAboutDialog) {
        AboutDialog(onDismiss = onDismissAboutDialog)
    }

    highlightsFor?.let { info ->
        com.winlator.star.ui.UpdateHighlightsDialog(
            info = info,
            onLater = { highlightsFor = null },
            onUpdate = {
                highlightsFor = null
                (context as? MainActivity)?.let { UpdateManager.downloadAndInstall(it, info) {} }
            },
        )
    }
    // The download card, whichever button started the download (pill, highlights, Settings, About).
    com.winlator.star.ui.UpdateHost()
}

@Composable
private fun AllFilesAccessDialog(onConfirm: () -> Unit, onDismiss: () -> Unit) {
    OutlinedAlertDialog(
        onDismissRequest = onDismiss,
        title = { Text("All Files Access Required") },
        text = {
            Text(
                "In order to grant access to additional storage devices such as USB storage, " +
                "the All Files Access permission must be granted. Press OK to open Android Settings."
            )
        },
        confirmButton = { TextButton(onClick = onConfirm) { Text("OK") } },
        dismissButton = { TextButton(onClick = onDismiss) { Text("Cancel") } },
    )
}

@Composable
private fun AboutDialog(onDismiss: () -> Unit) {
    val context = LocalContext.current
    val activity = context as? MainActivity
    var update by remember { mutableStateOf<UpdateManager.UpdateInfo?>(null) }
    LaunchedEffect(Unit) {
        UpdateManager.check(context) { info -> activity?.runOnUiThread { update = info } }
    }
    Dialog(onDismissRequest = onDismiss) {
        DeckDialogBars()
        DeckDialogScaled {
            Surface(
                shape = RoundedCornerShape(16.dp),
                color = androidx.compose.material3.MaterialTheme.colorScheme.surface,
                border = androidx.compose.foundation.BorderStroke(1.dp, androidx.compose.material3.MaterialTheme.colorScheme.outline),
                modifier = androidx.compose.ui.Modifier.fillMaxWidth()
            ) {
                Column(
                    modifier = androidx.compose.ui.Modifier
                        .fillMaxWidth()
                        .verticalScroll(rememberScrollState())
                        .padding(24.dp),
                    horizontalAlignment = androidx.compose.ui.Alignment.CenterHorizontally,
                    verticalArrangement = Arrangement.spacedBy(8.dp)
                ) {
                    // Logo + name
                    Image(
                        painter = painterResource(R.drawable.splash_logo),
                        contentDescription = null,
                        modifier = androidx.compose.ui.Modifier
                            .fillMaxWidth()
                            .padding(horizontal = 8.dp)
                    )
                    Text(
                        text = "Bannerlator Bionic",
                        fontSize = 20.sp,
                        fontWeight = FontWeight.Bold,
                        color = androidx.compose.material3.MaterialTheme.colorScheme.onSurface
                    )
                    val newer = update?.takeIf { it.isNewer }
                    Text(
                        // Read from BuildConfig so it tracks the gradle versionName automatically
                        // and never drifts from the real app version again.
                        text = "V ${BuildConfig.VERSION_NAME}" +
                            (newer?.let { " · latest V ${it.versionName}" } ?: ""),
                        fontSize = 13.sp,
                        color = com.winlator.star.ui.theme.OnSurfaceVariant
                    )
                    if (newer != null) {
                        Button(
                            onClick = { activity?.let { UpdateManager.downloadAndInstall(it, newer) {} } },
                            colors = ButtonDefaults.buttonColors(
                                containerColor = androidx.compose.ui.graphics.Color(0xFF4CAF50)
                            ),
                            modifier = androidx.compose.ui.Modifier.fillMaxWidth()
                        ) { Text("Update now", color = androidx.compose.ui.graphics.Color.White) }
                    }

                    Spacer(androidx.compose.ui.Modifier.height(4.dp))
                    Divider(color = com.winlator.star.ui.theme.Divider)
                    Spacer(androidx.compose.ui.Modifier.height(4.dp))

                    // Powered by
                    AboutSection(title = "Powered By") {
                        AboutRow("Wine",    "Windows compatibility layer")
                        AboutRow("Box64",   "x86_64 emulation on ARM")
                        AboutRow("FEX-Emu", "Fast x86 emulator")
                        AboutRow("Turnip",  "Open-source Vulkan driver")
                    }

                    Spacer(androidx.compose.ui.Modifier.height(4.dp))
                    Divider(color = com.winlator.star.ui.theme.Divider)
                    Spacer(androidx.compose.ui.Modifier.height(4.dp))

                    // Credits
                    AboutSection(title = "Credits") {
                        AboutRow("brunodev85",      "Winlator — original project")
                        AboutRow("MishaMixXx",      "Winlator Bionic")
                        AboutRow("The412Banner",    "Bannerlator")
                        AboutRow("ptitSeb",         "Box64")
                        AboutRow("WineHQ",          "Wine project")
                        AboutRow("Mesa / Freedreno","Turnip Vulkan driver")
                    }

                    Spacer(androidx.compose.ui.Modifier.height(8.dp))
                    TextButton(
                        onClick = onDismiss,
                        modifier = androidx.compose.ui.Modifier.fillMaxWidth()
                    ) { Text("Close") }
                }
            }
        }
    }
}

@Composable
private fun AboutSection(title: String, content: @Composable () -> Unit) {
    Column(modifier = androidx.compose.ui.Modifier.fillMaxWidth(), verticalArrangement = Arrangement.spacedBy(4.dp)) {
        Text(
            text = title,
            fontSize = 12.sp,
            fontWeight = FontWeight.SemiBold,
            color = androidx.compose.material3.MaterialTheme.colorScheme.primary,
            modifier = androidx.compose.ui.Modifier.padding(bottom = 2.dp)
        )
        content()
    }
}

@Composable
private fun AboutRow(name: String, description: String) {
    Row(
        modifier = androidx.compose.ui.Modifier.fillMaxWidth(),
        horizontalArrangement = Arrangement.SpaceBetween
    ) {
        Text(text = name, fontSize = 13.sp, fontWeight = FontWeight.Medium, color = androidx.compose.material3.MaterialTheme.colorScheme.onSurface)
        Spacer(androidx.compose.ui.Modifier.width(8.dp))
        Text(text = description, fontSize = 12.sp, color = com.winlator.star.ui.theme.OnSurfaceVariant)
    }
}
// BannerBot build test
