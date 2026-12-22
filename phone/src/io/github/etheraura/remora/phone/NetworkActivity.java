package io.github.etheraura.remora.phone;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.provider.Settings;

/** The pairing link and a restored app or session can all be the first screen opened. */
abstract class NetworkActivity extends Activity {
    // The phone also builds with the Android 36 SDK.
    static final String PERMISSION = "android.permission.ACCESS_LOCAL_NETWORK";
    static final String EXPLANATION = "Remora needs local network access to reach your computer. "
            + "Allow Nearby devices in Permissions to connect.";
    private static final int REQUEST_NETWORK = 37;
    private static final String ASKED = "askedLocalNetwork";
    private boolean asked;
    private AlertDialog denied;

    static boolean allowed(Context context) {
        return Build.VERSION.SDK_INT < 37
                || context.checkSelfPermission(PERMISSION) == PackageManager.PERMISSION_GRANTED;
    }

    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        asked = saved != null && saved.getBoolean(ASKED);
    }

    @Override
    protected void onSaveInstanceState(Bundle state) {
        state.putBoolean(ASKED, asked);
        super.onSaveInstanceState(state);
    }

    @Override
    protected void onDestroy() {
        if (denied != null) denied.dismiss();
        super.onDestroy();
    }

    /** The empty computer list and an invalid pairing code require no network access. */
    protected boolean needsNetwork() {
        return true;
    }

    /** Called on resume, including after a grant in the system prompt or Settings. */
    protected abstract void resumeContent();

    @Override
    protected void onResume() {
        super.onResume();
        if (isFinishing()) return;
        if (!needsNetwork() || allowed(this)) {
            if (denied != null) denied.dismiss();
            denied = null;
            asked = false;
            resumeContent();
        } else if (!asked) {
            requestNetwork();
        } else if (denied == null) {
            AlertDialog.Builder dialog = new AlertDialog.Builder(this)
                    .setTitle("Local network permission needed")
                    .setMessage(EXPLANATION)
                    .setNegativeButton("Cancel", (d, button) -> finish())
                    .setOnCancelListener(d -> finish());
            if (shouldShowRequestPermissionRationale(PERMISSION)) {
                dialog.setPositiveButton("Try again", (d, button) -> requestNetwork());
            } else {
                dialog.setPositiveButton("Open settings", (d, button) -> {
                    denied = null;
                    startActivity(new Intent(Settings.ACTION_APPLICATION_DETAILS_SETTINGS,
                            Uri.fromParts("package", getPackageName(), null)));
                });
            }
            denied = dialog.show();
        }
    }

    private void requestNetwork() {
        denied = null;
        asked = true;
        requestPermissions(new String[]{PERMISSION}, REQUEST_NETWORK);
    }
}
