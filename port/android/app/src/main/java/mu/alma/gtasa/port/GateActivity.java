package mu.alma.gtasa.port;

import android.Manifest;
import android.app.Activity;
import android.app.AlertDialog;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.graphics.Color;
import android.graphics.drawable.GradientDrawable;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.provider.Settings;
import android.text.InputType;
import android.util.DisplayMetrics;
import android.view.Display;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowManager;
import android.widget.ArrayAdapter;
import android.widget.Button;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.ListView;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.Spinner;
import android.widget.Switch;
import android.widget.TextView;
import android.widget.Toast;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileReader;
import java.io.FileWriter;
import java.io.IOException;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Comparator;
import java.util.HashSet;
import java.util.List;
import java.util.Set;

/**
 * The launcher. It checks the player's own game files and storage access, and
 * offers the settings the game cannot show before it starts: the game folder,
 * the resolution, fullscreen, the graphics driver and the on-screen controls.
 * PLAY writes those settings to launcher.conf and starts SDLActivity.
 */
public class GateActivity extends Activity {

    private static final int REQUEST_STORAGE = 1;

    private SharedPreferences prefs;

    private TextView status;
    private EditText dirField;
    private Spinner resolutionSpinner;
    private Spinner rendererSpinner;
    private Switch fullscreenSwitch;
    private Switch controlsSwitch;
    private Switch soundSwitch;
    private SliderRow scaleRow, opacityRow, lookRow;

    private final List<int[]> resolutions = new ArrayList<int[]>();
    private final List<String> resolutionLabels = new ArrayList<String>();
    private int nativeWidth, nativeHeight;

    private AlertDialog dialog;

    // a label on the left, its value on the right, and a seek bar under them
    private static final class SliderRow {
        SeekBar bar;
        TextView value;
        int min, max;

        int get() {
            return min + bar.getProgress();
        }

        void set(int v) {
            bar.setProgress(Math.max(0, Math.min(max - min, v - min)));
        }
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        prefs = getSharedPreferences(LauncherSettings.PREFS, MODE_PRIVATE);
        setContentView(buildUi());
        autoDetectGameFolder();
        updateStatus();
    }

    @Override
    protected void onResume() {
        super.onResume();
        updateStatus();
    }

    @Override
    protected void onPause() {
        super.onPause();
        saveSettings();
        dismissDialog();
    }

    // ---- the launcher's screen -------------------------------------------

    private View buildUi() {
        ScrollView scroll = new ScrollView(this);
        scroll.setBackgroundColor(0xFF0E1012);
        scroll.setFillViewport(true);

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(dp(28), dp(20), dp(28), dp(28));
        scroll.addView(root, new ScrollView.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        TextView title = text("GTA SA Port", 27, 0xFFF3F5F6, true);
        root.addView(title);

        TextView buildLabel = text("Build " + installedVersion(), 13, 0xFF9CCC65, true);
        buildLabel.setPadding(0, dp(2), 0, 0);
        root.addView(buildLabel);

        TextView subtitle = text(
                "The PC San Andreas engine on Android. The APK ships no game files: "
                        + "it runs your own copy of GTA San Andreas v1.0.", 13, 0xFF9AA4AA, false);
        subtitle.setPadding(0, dp(4), 0, dp(14));
        root.addView(subtitle);

        status = text("", 14, 0xFFF3F5F6, false);
        status.setPadding(dp(14), dp(12), dp(14), dp(12));
        GradientDrawable statusBackground = new GradientDrawable();
        statusBackground.setColor(0xFF191D21);
        statusBackground.setCornerRadius(dp(10));
        status.setBackground(statusBackground);
        root.addView(status, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        LinearLayout accessButtons = new LinearLayout(this);
        accessButtons.setOrientation(LinearLayout.HORIZONTAL);
        accessButtons.setPadding(0, dp(10), 0, dp(4));
        Button grant = new Button(this);
        grant.setText("Grant storage access");
        grant.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                requestStorageAccess();
            }
        });
        Button recheck = new Button(this);
        recheck.setText("Recheck files");
        recheck.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                updateStatus();
            }
        });
        LinearLayout.LayoutParams buttonParams = new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        buttonParams.setMargins(0, 0, dp(8), 0);
        accessButtons.addView(grant, buttonParams);
        accessButtons.addView(recheck, new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        root.addView(accessButtons);

        Button logButton = new Button(this);
        logButton.setText("Copy log (port.log)");
        logButton.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                copyLog();
            }
        });
        root.addView(logButton, matchWrap());

        // game folder
        addSection(root, "GAME FILES");
        dirField = new EditText(this);
        dirField.setSingleLine(true);
        dirField.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_URI);
        dirField.setText(prefs.getString(LauncherSettings.KEY_DIR, LauncherSettings.DEFAULT_DIR));
        dirField.setTextColor(0xFFE8ECEE);
        dirField.setHintTextColor(0xFF6B747A);
        root.addView(dirField, matchWrap());

        LinearLayout folderButtons = new LinearLayout(this);
        folderButtons.setOrientation(LinearLayout.HORIZONTAL);
        Button chooseFolder = new Button(this);
        chooseFolder.setText("Choose folder");
        chooseFolder.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                showFolderPicker();
            }
        });
        Button findFolder = new Button(this);
        findFolder.setText("Find automatically");
        findFolder.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                if (!autoDetectGameFolder())
                    Toast.makeText(GateActivity.this,
                            "No game folder found. Tap Choose folder and pick the folder "
                                    + "that contains models/ and data/.",
                            Toast.LENGTH_LONG).show();
                updateStatus();
            }
        });
        LinearLayout.LayoutParams folderButtonParams = new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        folderButtonParams.setMargins(0, 0, dp(8), 0);
        folderButtons.addView(chooseFolder, folderButtonParams);
        folderButtons.addView(findFolder, new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        root.addView(folderButtons, matchWrap());

        TextView folderNote = text(
                "The game files can live in any folder. Pick the one that contains models/ "
                        + "and data/ \u2014 for example Download/GTA San Andreas. The default is "
                        + LauncherSettings.DEFAULT_DIR + ".",
                12, 0xFF7D878D, false);
        folderNote.setPadding(0, dp(2), 0, dp(4));
        root.addView(folderNote);

        // display
        addSection(root, "DISPLAY");
        buildResolutions();
        resolutionSpinner = new Spinner(this);
        ArrayAdapter<String> resolutionAdapter = new ArrayAdapter<String>(this,
                android.R.layout.simple_spinner_item, resolutionLabels);
        resolutionAdapter.setDropDownViewResource(android.R.layout.simple_spinner_dropdown_item);
        resolutionSpinner.setAdapter(resolutionAdapter);
        resolutionSpinner.setSelection(savedResolutionIndex());
        addRow(root, "Resolution", resolutionSpinner, true);

        fullscreenSwitch = new Switch(this);
        fullscreenSwitch.setChecked(prefs.getBoolean(LauncherSettings.KEY_FULLSCREEN, true));
        addRow(root, "Fullscreen", fullscreenSwitch, false);

        // graphics
        addSection(root, "GRAPHICS");
        rendererSpinner = new Spinner(this);
        ArrayAdapter<String> rendererAdapter = new ArrayAdapter<String>(this,
                android.R.layout.simple_spinner_item,
                new String[]{"OpenGL ES 2 (system driver)", "Vulkan 1.3 (Mesa Turnip, experimental)"});
        rendererAdapter.setDropDownViewResource(android.R.layout.simple_spinner_dropdown_item);
        rendererSpinner.setAdapter(rendererAdapter);
        rendererSpinner.setSelection("vulkan".equals(prefs.getString(LauncherSettings.KEY_RENDERER, "gles2")) ? 1 : 0);
        addRow(root, "Driver", rendererSpinner, true);
        TextView rendererNote = text(
                "Vulkan is experimental and requires the private Turnip driver. If startup fails, select OpenGL again.",
                12, 0xFF7D878D, false);
        rendererNote.setPadding(0, dp(2), 0, dp(4));
        root.addView(rendererNote);

        // audio: a switch for a device whose OpenSL output misbehaves
        addSection(root, "AUDIO");
        soundSwitch = new Switch(this);
        soundSwitch.setChecked(prefs.getBoolean(LauncherSettings.KEY_AUDIO, true));
        addRow(root, "Sound", soundSwitch, false);
        TextView audioNote = text(
                "Turn Sound off if the game freezes while a cutscene or the radio loads: "
                        + "the audio engine then runs silently instead of waiting on the output.",
                12, 0xFF7D878D, false);
        audioNote.setPadding(0, dp(2), 0, dp(4));
        root.addView(audioNote);

        // touch controls
        addSection(root, "TOUCH CONTROLS");
        controlsSwitch = new Switch(this);
        controlsSwitch.setChecked(prefs.getBoolean(LauncherSettings.KEY_CONTROLS, true));
        addRow(root, "On-screen controls", controlsSwitch, false);

        scaleRow = addSlider(root, "Button size", 70, 140,
                prefs.getInt(LauncherSettings.KEY_CONTROL_SCALE, 100));
        opacityRow = addSlider(root, "Opacity", 20, 100,
                prefs.getInt(LauncherSettings.KEY_CONTROL_OPACITY, 55));
        lookRow = addSlider(root, "Look sensitivity", 30, 250,
                prefs.getInt(LauncherSettings.KEY_LOOK_SENSITIVITY, 100));

        // play
        Button play = new Button(this);
        play.setText("PLAY");
        play.setTextSize(20);
        play.setTextColor(Color.WHITE);
        GradientDrawable playBackground = new GradientDrawable();
        playBackground.setColor(0xFF3F9B4A);
        playBackground.setCornerRadius(dp(12));
        play.setBackground(playBackground);
        LinearLayout.LayoutParams playParams = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(60));
        playParams.topMargin = dp(22);
        play.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                startGame();
            }
        });
        root.addView(play, playParams);

        TextView footer = text(
                "Controls: left stick moves, the right stick turns the camera, Cross fires or "
                        + "accelerates, Square sprints or brakes, Triangle jumps or pulls the "
                        + "handbrake, Circle enters or exits a vehicle. L1/L2 and R1/R2 are the "
                        + "shoulders, Start pauses and Select changes the camera. A paired "
                        + "controller works too.",
                12, 0xFF737D83, false);
        footer.setPadding(0, dp(14), 0, 0);
        root.addView(footer);

        return scroll;
    }

    private void buildResolutions() {
        Display display = getWindowManager().getDefaultDisplay();
        DisplayMetrics metrics = new DisplayMetrics();
        display.getRealMetrics(metrics);
        nativeWidth = Math.max(metrics.widthPixels, metrics.heightPixels);
        nativeHeight = Math.min(metrics.widthPixels, metrics.heightPixels);

        Set<String> seen = new HashSet<String>();
        addResolution(nativeWidth, nativeHeight, "Native", seen);

        List<int[]> extra = new ArrayList<int[]>();
        if (Build.VERSION.SDK_INT >= 23) {
            try {
                for (Display.Mode mode : display.getSupportedModes()) {
                    int w = Math.max(mode.getPhysicalWidth(), mode.getPhysicalHeight());
                    int h = Math.min(mode.getPhysicalWidth(), mode.getPhysicalHeight());
                    extra.add(new int[]{w, h});
                }
            } catch (Exception ignored) {
                // some drivers report none
            }
        }
        int[][] common = {
                {1920, 1080}, {1600, 900}, {1366, 768}, {1280, 720}, {1280, 800},
                {1024, 768}, {960, 540}, {800, 600},
        };
        for (int[] size : common)
            extra.add(size);

        Collections.sort(extra, new Comparator<int[]>() {
            @Override
            public int compare(int[] a, int[] b) {
                if (a[0] != b[0])
                    return b[0] - a[0];
                return b[1] - a[1];
            }
        });
        for (int[] size : extra)
            addResolution(size[0], size[1], null, seen);

        // a screen smaller than the game's smallest mode still gets an entry; the
        // port then takes the display's largest mode by itself
        if (resolutions.isEmpty()) {
            resolutions.add(new int[]{nativeWidth, nativeHeight});
            resolutionLabels.add("Native (" + nativeWidth + " x " + nativeHeight + ")");
        }
    }

    private void addResolution(int w, int h, String prefix, Set<String> seen) {
        if (w < 640 || h < 480 || w > nativeWidth || h > nativeHeight)
            return;
        String value = w + "x" + h;
        if (!seen.add(value))
            return;
        resolutions.add(new int[]{w, h});
        resolutionLabels.add(prefix == null ? w + " x " + h : prefix + " (" + w + " x " + h + ")");
    }

    private int savedResolutionIndex() {
        String saved = prefs.getString(LauncherSettings.KEY_RESOLUTION, "");
        for (int i = 0; i < resolutions.size(); i++) {
            int[] size = resolutions.get(i);
            if (saved.equals(size[0] + "x" + size[1]))
                return i;
        }
        return 0;
    }

    private void addSection(LinearLayout root, String title) {
        TextView section = text(title, 13, 0xFF8BC34A, true);
        section.setPadding(0, dp(22), 0, dp(4));
        root.addView(section);
    }

    private void addRow(LinearLayout root, String label, View control, boolean wide) {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        row.setPadding(0, dp(6), 0, dp(6));
        TextView name = text(label, 15, 0xFFE8ECEE, false);
        row.addView(name, new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        if (wide) {
            row.addView(control, new LinearLayout.LayoutParams(0,
                    ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        } else {
            row.addView(control, new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        }
        root.addView(row, matchWrap());
    }

    private SliderRow addSlider(LinearLayout root, String label, final int min, final int max, int initial) {
        final SliderRow row = new SliderRow();
        row.min = min;
        row.max = max;

        LinearLayout header = new LinearLayout(this);
        header.setOrientation(LinearLayout.HORIZONTAL);
        header.setPadding(0, dp(6), 0, 0);
        TextView name = text(label, 15, 0xFFE8ECEE, false);
        row.value = text("", 15, 0xFF9CCC65, true);
        row.value.setGravity(Gravity.RIGHT);
        header.addView(name, new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        header.addView(row.value);
        root.addView(header, matchWrap());

        row.bar = new SeekBar(this);
        row.bar.setMax(max - min);
        row.bar.setProgress(Math.max(0, Math.min(max - min, initial - min)));
        row.bar.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override
            public void onProgressChanged(SeekBar seekBar, int progress, boolean fromUser) {
                row.value.setText(row.get() + "%");
            }

            @Override
            public void onStartTrackingTouch(SeekBar seekBar) {
            }

            @Override
            public void onStopTrackingTouch(SeekBar seekBar) {
            }
        });
        row.value.setText(row.get() + "%");
        root.addView(row.bar, matchWrap());
        return row;
    }

    private LinearLayout.LayoutParams matchWrap() {
        return new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
    }

    private TextView text(String value, float size, int color, boolean bold) {
        TextView view = new TextView(this);
        view.setText(value);
        view.setTextSize(size);
        view.setTextColor(color);
        if (bold)
            view.setTypeface(view.getTypeface(), android.graphics.Typeface.BOLD);
        return view;
    }

    private int dp(float value) {
        return Math.round(value * getResources().getDisplayMetrics().density);
    }

    // ---- game files and access -------------------------------------------

    private File currentDir() {
        String path = dirField != null ? dirField.getText().toString().trim() : "";
        if (path.isEmpty())
            path = LauncherSettings.DEFAULT_DIR;
        return new File(path);
    }

    private boolean gameFilesPresent(File dir) {
        return new File(dir, "models/gta3.img").isFile()
                && new File(dir, "data/gta.dat").isFile();
    }

    private boolean hasStorageAccess() {
        if (Build.VERSION.SDK_INT >= 30)
            return Environment.isExternalStorageManager();
        return checkSelfPermission(Manifest.permission.READ_EXTERNAL_STORAGE)
                == PackageManager.PERMISSION_GRANTED;
    }

    private void updateStatus() {
        if (status == null)
            return;
        File dir = currentDir();
        boolean files = gameFilesPresent(dir);
        boolean access = hasStorageAccess();
        int mods = files ? countModFiles(new File(dir, "modloader"), 0) : 0;
        StringBuilder out = new StringBuilder();
        out.append(files ? "Game files found \u2713" : "Game files not found");
        out.append('\n').append(dir.getAbsolutePath());
        out.append('\n').append(access ? "Storage access: granted" : "Storage access: needed");
        out.append('\n').append(mods > 0
                ? "Mods: " + mods + " file" + (mods == 1 ? "" : "s") + " in modloader/"
                : "Mods: none (put PC mods in modloader/)");
        out.append('\n').append("Build: ").append(installedVersion());
        status.setText(out.toString());
        status.setTextColor(files && access ? 0xFF9BE59B : 0xFFFFC777);
    }

    /** The files in the player's modloader folder, a bound so a huge folder can't stall the launcher. */
    private static int countModFiles(File folder, int depth) {
        if (depth > 8)
            return 0;
        File[] entries = folder.listFiles();
        if (entries == null)
            return 0;
        int count = 0;
        for (File entry : entries) {
            if (count > 5000)
                break;
            if (entry.isDirectory())
                count += countModFiles(entry, depth + 1);
            else
                count++;
        }
        return count;
    }

    private void startGame() {
        saveSettings();
        File dir = currentDir();
        if (!hasStorageAccess()) {
            showStorageDialog();
            return;
        }
        if (!gameFilesPresent(dir)) {
            showFilesDialog(dir);
            return;
        }
        if (!writeLauncherConf(dir))
            return;
        startActivity(new Intent(this, GameActivity.class));
    }

    private void saveSettings() {
        if (prefs == null || dirField == null)
            return;
        int[] size = selectedResolution();
        prefs.edit()
                .putString(LauncherSettings.KEY_DIR, dirField.getText().toString().trim())
                .putString(LauncherSettings.KEY_RESOLUTION, size[0] + "x" + size[1])
                .putBoolean(LauncherSettings.KEY_FULLSCREEN, fullscreenSwitch.isChecked())
                .putString(LauncherSettings.KEY_RENDERER, selectedRenderer())
                .putBoolean(LauncherSettings.KEY_CONTROLS, controlsSwitch.isChecked())
                .putBoolean(LauncherSettings.KEY_AUDIO, soundSwitch.isChecked())
                .putInt(LauncherSettings.KEY_CONTROL_SCALE, scaleRow.get())
                .putInt(LauncherSettings.KEY_CONTROL_OPACITY, opacityRow.get())
                .putInt(LauncherSettings.KEY_LOOK_SENSITIVITY, lookRow.get())
                .apply();
    }

    private String selectedRenderer() {
        return rendererSpinner != null && rendererSpinner.getSelectedItemPosition() == 1 ? "vulkan" : "gles2";
    }

    private int[] selectedResolution() {
        int index = resolutionSpinner.getSelectedItemPosition();
        if (resolutions.isEmpty() || index < 0)
            return new int[]{nativeWidth, nativeHeight};
        return resolutions.get(Math.min(resolutions.size() - 1, index));
    }

    /** The native entry point (main.c) reads these before starting the game. */
    private boolean writeLauncherConf(File dir) {
        int[] size = selectedResolution();
        StringBuilder out = new StringBuilder();
        out.append("datadir=").append(dir.getAbsolutePath()).append('\n');
        out.append("resolution=").append(size[0]).append('x').append(size[1]).append('\n');
        out.append("fullscreen=").append(fullscreenSwitch.isChecked() ? 1 : 0).append('\n');
        out.append("renderer=").append(selectedRenderer()).append('\n');
        out.append("audio=").append(soundSwitch.isChecked() ? "on" : "off").append('\n');
        try {
            FileWriter writer = new FileWriter(new File(getFilesDir(), "launcher.conf"));
            writer.write(out.toString());
            writer.close();
            return true;
        } catch (IOException e) {
            Toast.makeText(this, "Could not write the launcher settings: " + e.getMessage(),
                    Toast.LENGTH_LONG).show();
            return false;
        }
    }

    // ---- the installed build and the log ----------------------------------

    private String installedVersion() {
        try {
            PackageInfo info = getPackageManager().getPackageInfo(getPackageName(), 0);
            return info.versionName + " (" + info.versionCode + ")";
        } catch (Exception e) {
            return "unknown";
        }
    }

    /** The log the native entry point writes: in the game folder, or the default one. */
    private File logFile() {
        File inGame = new File(currentDir(), "port.log");
        File fallback = new File(LauncherSettings.DEFAULT_DIR, "port.log");
        if (inGame.isFile() && (!fallback.isFile() || inGame.length() >= fallback.length()))
            return inGame;
        return fallback.isFile() ? fallback : inGame;
    }

    private void copyLog() {
        File file = logFile();
        if (!file.isFile() || file.length() == 0) {
            Toast.makeText(this, "No log yet. Start the game once, then copy it.", Toast.LENGTH_LONG).show();
            return;
        }
        StringBuilder out = new StringBuilder();
        try (BufferedReader reader = new BufferedReader(new FileReader(file))) {
            char[] buffer = new char[8192];
            int n;
            while ((n = reader.read(buffer)) > 0)
                out.append(buffer, 0, n);
        } catch (IOException e) {
            Toast.makeText(this, "Could not read " + file + ": " + e.getMessage(), Toast.LENGTH_LONG).show();
            return;
        }
        // the end is what matters, and the clipboard has a size limit
        if (out.length() > 200000)
            out.delete(0, out.length() - 200000);
        ClipboardManager clipboard = (ClipboardManager) getSystemService(Context.CLIPBOARD_SERVICE);
        clipboard.setPrimaryClip(ClipData.newPlainText("GTA SA Port log", out.toString()));
        Toast.makeText(this, "Log copied (" + out.length() + " chars) from " + file.getAbsolutePath(),
                Toast.LENGTH_LONG).show();
    }

    // ---- storage access --------------------------------------------------

    private void requestStorageAccess() {
        if (Build.VERSION.SDK_INT >= 30) {
            Intent intent = new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION);
            intent.setData(Uri.parse("package:" + getPackageName()));
            try {
                startActivity(intent);
            } catch (Exception e) {
                startActivity(new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION));
            }
        } else {
            requestPermissions(new String[]{Manifest.permission.READ_EXTERNAL_STORAGE}, REQUEST_STORAGE);
        }
    }

    private void showStorageDialog() {
        dismissDialog();
        dialog = new AlertDialog.Builder(this)
                .setTitle("Storage access")
                .setMessage("GTA SA Port reads your own game files from:\n\n" + currentDir().getAbsolutePath()
                        + "\n\nAndroid needs \"All files access\" for that folder.")
                .setPositiveButton("Grant", (d, w) -> {
                    dialog = null;
                    requestStorageAccess();
                })
                .setNegativeButton("Not now", (d, w) -> dialog = null)
                .setCancelable(true)
                .show();
    }

    private void showFilesDialog(File dir) {
        dismissDialog();
        dialog = new AlertDialog.Builder(this)
                .setTitle("Game files needed")
                .setMessage("GTA SA Port does not include the game.\n\n"
                        + "Copy your own GTA San Andreas PC v1.0 files into any folder you like, "
                        + "then point the port at it. The default is:\n\n"
                        + dir.getAbsolutePath()
                        + "\n\nThe folder must contain models/, data/, audio/, anim/, text/ and movies/ "
                        + "(at least models/gta3.img and data/gta.dat).\n\n"
                        + "Use a USB cable from a PC or a file manager to copy them, then tap Recheck. "
                        + "If you already put them somewhere else, tap Choose folder.")
                .setPositiveButton("Recheck", (d, w) -> {
                    dialog = null;
                    updateStatus();
                })
                .setNeutralButton("Choose folder", (d, w) -> {
                    dialog = null;
                    showFolderPicker();
                })
                .setNegativeButton("Close", (d, w) -> dialog = null)
                .setCancelable(true)
                .show();
    }

    private void dismissDialog() {
        if (dialog != null) {
            dialog.dismiss();
            dialog = null;
        }
    }

    // ---- choosing the game folder ----------------------------------------

    /** Where the picker opens: the current folder, its nearest existing parent, or storage. */
    private File pickerStart() {
        File dir = currentDir();
        while (dir != null && !dir.isDirectory())
            dir = dir.getParentFile();
        if (dir == null)
            dir = Environment.getExternalStorageDirectory();
        return dir;
    }

    private void showFolderPicker() {
        dismissDialog();
        new FolderPicker().show(pickerStart());
    }

    /**
     * The game folder if it is already somewhere obvious, so a player who
     * extracted the files into Download or made "GTA San Andreas" does not have
     * to type the path. Looks at the usual names first, then one level deep.
     */
    private File findGameFolder() {
        File ext = Environment.getExternalStorageDirectory();
        String[] names = {"GTA-SA", "GTA SA", "GTA San Andreas", "GTASA", "gta-sa",
                "gta sa", "GTA_SA", "San Andreas", "GTA", "gtasa"};
        List<File> candidates = new ArrayList<File>();
        candidates.add(ext);
        for (String name : names)
            candidates.add(new File(ext, name));
        for (String parent : new String[]{"Download", "Documents", "Games", "GTA"}) {
            File dir = new File(ext, parent);
            candidates.add(dir);
            for (String name : names)
                candidates.add(new File(dir, name));
        }
        for (File dir : candidates) {
            if (dir.isDirectory() && gameFilesPresent(dir))
                return dir;
        }
        int[] budget = {300};
        for (String parent : new String[]{"", "Download", "Documents"}) {
            File found = scanForGameFolder(parent.isEmpty() ? ext : new File(ext, parent), 1, budget);
            if (found != null)
                return found;
        }
        return null;
    }

    private static boolean skipWhenScanning(String name) {
        return name.startsWith(".") || name.equals("Android") || name.equals("DCIM")
                || name.equals("Music") || name.equals("Movies") || name.equals("Pictures")
                || name.equals("Podcasts") || name.equals("Ringtones") || name.equals("Alarms")
                || name.equals("Notifications") || name.equals("Recordings");
    }

    private File scanForGameFolder(File dir, int depth, int[] budget) {
        File[] entries = dir.listFiles();
        if (entries == null)
            return null;
        for (File entry : entries) {
            if (budget[0]-- <= 0)
                return null;
            String name = entry.getName();
            if (!entry.isDirectory() || skipWhenScanning(name))
                continue;
            if (gameFilesPresent(entry))
                return entry;
            if (depth > 0) {
                File found = scanForGameFolder(entry, depth - 1, budget);
                if (found != null)
                    return found;
            }
        }
        return null;
    }

    /** Prefills the field when the saved folder is wrong but the files are somewhere obvious. */
    private boolean autoDetectGameFolder() {
        if (dirField == null)
            return false;
        if (gameFilesPresent(currentDir()))
            return true;
        File found = findGameFolder();
        if (found == null)
            return false;
        dirField.setText(found.getAbsolutePath());
        Toast.makeText(this, "Found the game files in " + found.getAbsolutePath(),
                Toast.LENGTH_LONG).show();
        return true;
    }

    /** A simple in-app folder browser, so nobody has to type a path by hand. */
    private final class FolderPicker {
        private final File[] dir = new File[1];
        private final List<File> children = new ArrayList<File>();
        private TextView pathView;
        private TextView stateView;
        private ArrayAdapter<String> adapter;

        void show(File start) {
            dir[0] = start;

            LinearLayout layout = new LinearLayout(GateActivity.this);
            layout.setOrientation(LinearLayout.VERTICAL);
            layout.setPadding(dp(20), dp(10), dp(20), dp(0));

            pathView = text("", 14, 0xFFE8ECEE, true);
            stateView = text("", 12, 0xFF9AA4AA, false);
            stateView.setPadding(0, dp(2), 0, dp(8));

            LinearLayout nav = new LinearLayout(GateActivity.this);
            nav.setOrientation(LinearLayout.HORIZONTAL);
            Button up = new Button(GateActivity.this);
            up.setText("Up");
            up.setOnClickListener(new View.OnClickListener() {
                @Override
                public void onClick(View v) {
                    File parent = dir[0].getParentFile();
                    if (parent != null) {
                        dir[0] = parent;
                        refresh();
                    }
                }
            });
            Button newFolder = new Button(GateActivity.this);
            newFolder.setText("New folder");
            newFolder.setOnClickListener(new View.OnClickListener() {
                @Override
                public void onClick(View v) {
                    newFolderDialog();
                }
            });
            LinearLayout.LayoutParams half = new LinearLayout.LayoutParams(0,
                    ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
            half.setMargins(0, 0, dp(8), 0);
            nav.addView(up, half);
            nav.addView(newFolder, new LinearLayout.LayoutParams(0,
                    ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

            adapter = new ArrayAdapter<String>(GateActivity.this,
                    android.R.layout.simple_list_item_1);
            ListView list = new ListView(GateActivity.this);
            list.setAdapter(adapter);
            list.setOnItemClickListener((parent, view, position, id) -> {
                if (position >= 0 && position < children.size()) {
                    dir[0] = children.get(position);
                    refresh();
                }
            });

            layout.addView(pathView, matchWrap());
            layout.addView(stateView, matchWrap());
            layout.addView(nav, matchWrap());
            layout.addView(list, new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, dp(250)));

            dialog = new AlertDialog.Builder(GateActivity.this)
                    .setTitle("Choose the game folder")
                    .setView(layout)
                    .setPositiveButton("Use this folder", (d, w) -> {
                        dialog = null;
                        dirField.setText(dir[0].getAbsolutePath());
                        updateStatus();
                    })
                    .setNegativeButton("Cancel", (d, w) -> dialog = null)
                    .setCancelable(true)
                    .create();
            dialog.show();
            refresh();
        }

        void refresh() {
            pathView.setText(dir[0].getAbsolutePath());
            boolean valid = gameFilesPresent(dir[0]);
            stateView.setText(valid
                    ? "Game files found here \u2713"
                    : "No models/gta3.img and data/gta.dat here yet");
            stateView.setTextColor(valid ? 0xFF9BE59B : 0xFF9AA4AA);

            children.clear();
            adapter.clear();
            File[] entries = dir[0].listFiles();
            if (entries == null) {
                adapter.add("Cannot read this folder \u2014 grant storage access first");
                adapter.notifyDataSetChanged();
                return;
            }
            List<File> dirs = new ArrayList<File>();
            for (File entry : entries) {
                if (entry.isDirectory() && !entry.getName().startsWith("."))
                    dirs.add(entry);
            }
            Collections.sort(dirs, new Comparator<File>() {
                @Override
                public int compare(File a, File b) {
                    return a.getName().compareToIgnoreCase(b.getName());
                }
            });
            if (dirs.size() > 300)
                dirs = dirs.subList(0, 300);
            children.addAll(dirs);
            for (File d : children) {
                adapter.add(d.getName()
                        + (gameFilesPresent(d) ? "    \u2713 game files" : ""));
            }
            adapter.notifyDataSetChanged();
        }

        void newFolderDialog() {
            final EditText input = new EditText(GateActivity.this);
            input.setSingleLine(true);
            input.setHint("Folder name, e.g. GTA-SA");
            new AlertDialog.Builder(GateActivity.this)
                    .setTitle("New folder in " + dir[0].getName())
                    .setView(input)
                    .setPositiveButton("Create", (d, w) -> {
                        String name = input.getText().toString().trim();
                        if (name.isEmpty())
                            return;
                        File created = new File(dir[0], name);
                        if (created.isDirectory() || created.mkdir()) {
                            dir[0] = created;
                            refresh();
                        } else {
                            Toast.makeText(GateActivity.this,
                                    "Could not create the folder here. Grant storage access "
                                            + "or pick another place.",
                                    Toast.LENGTH_LONG).show();
                        }
                    })
                    .setNegativeButton("Cancel", null)
                    .show();
        }
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] results) {
        super.onRequestPermissionsResult(requestCode, permissions, results);
        if (requestCode == REQUEST_STORAGE)
            updateStatus();
    }
}
