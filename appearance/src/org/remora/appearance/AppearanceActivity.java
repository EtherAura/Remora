package org.remora.appearance;

import android.app.Activity;
import android.os.Bundle;
import android.view.View;
import android.widget.LinearLayout;
import android.widget.Switch;
import android.widget.TextView;

public final class AppearanceActivity extends Activity {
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
    }
}
