package org.remora.appearance;

import android.Manifest;
import android.app.Activity;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageManager;
import android.os.Bundle;
import android.provider.Settings;
import android.view.View;
import android.widget.LinearLayout;
import android.widget.Switch;
import android.widget.TextView;

public final class AppearanceActivity extends Activity {
    private static final String LAUNCHER = "com.android.launcher3";
    // Remora's Launcher3 patch reads the setting and declares the marker.
    private static final String HIDE_TASKBAR = "remora_taskbar_hide_on_home";
    private static final String HIDE_TASKBAR_MARKER = "org.remora.taskbar_hide_on_home";

    @Override
    public void onCreate(Bundle state) {
        super.onCreate(state);
        LinearLayout content = new LinearLayout(this);
        content.setOrientation(LinearLayout.VERTICAL);
        int padding = Math.round(24 * getResources().getDisplayMetrics().density);
        content.setPadding(padding, padding, padding, padding);
        content.setId(View.generateViewId());
        setContentView(content);
        // The app targets API 36, where the activity lays out edge-to-edge.
        content.setOnApplyWindowInsetsListener((view, insets) -> {
            var bars = insets.getInsets(android.view.WindowInsets.Type.systemBars());
            view.setPadding(padding + bars.left, padding + bars.top, padding + bars.right,
                    padding + bars.bottom);
            return insets;
        });

        Switch follow = new Switch(this);
        follow.setText(R.string.follow_desktop);
        follow.setChecked(AppearanceProvider.preferences(this).getBoolean("enabled", false));
        follow.setOnCheckedChangeListener((button, enabled) ->
                AppearanceProvider.preferences(this).edit().putBoolean("enabled", enabled).apply());
        content.addView(follow);

        TextView description = new TextView(this);
        description.setText(R.string.description);
        content.addView(description);

        addTaskbarOption(content, padding);
    }

    private void addTaskbarOption(LinearLayout content, int spacing) {
        boolean supported = launcherReadsTaskbarSetting();
        boolean permitted = checkSelfPermission(Manifest.permission.WRITE_SECURE_SETTINGS)
                == PackageManager.PERMISSION_GRANTED;

        Switch taskbar = new Switch(this);
        taskbar.setText(R.string.show_taskbar);
        taskbar.setPadding(0, spacing, 0, 0);
        taskbar.setChecked(Settings.Secure.getInt(getContentResolver(), HIDE_TASKBAR, 0) == 0);
        taskbar.setEnabled(supported && permitted);
        taskbar.setOnCheckedChangeListener((button, show) ->
                Settings.Secure.putInt(getContentResolver(), HIDE_TASKBAR, show ? 0 : 1));
        content.addView(taskbar);

        TextView description = new TextView(this);
        description.setText(!supported ? R.string.taskbar_needs_image
                : !permitted ? R.string.taskbar_needs_permission : R.string.taskbar_description);
        content.addView(description);
    }

    private boolean launcherReadsTaskbarSetting() {
        try {
            ApplicationInfo launcher = getPackageManager().getApplicationInfo(LAUNCHER,
                    PackageManager.ApplicationInfoFlags.of(PackageManager.GET_META_DATA));
            return launcher.metaData != null && launcher.metaData.getBoolean(HIDE_TASKBAR_MARKER);
        } catch (PackageManager.NameNotFoundException e) {
            return false;
        }
    }
}
