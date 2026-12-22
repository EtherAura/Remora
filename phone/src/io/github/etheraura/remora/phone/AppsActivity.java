package io.github.etheraura.remora.phone;

import android.content.Intent;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.os.Handler;
import android.os.Looper;
import android.util.LruCache;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.BaseAdapter;
import android.widget.GridView;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.TextView;

import java.util.ArrayList;
import java.util.Collections;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * One source's apps, as a launcher shows them: icon and name, tap to open. Always ask for the
 * current list. Only missing or stale visible icons need their own connection.
 */
public final class AppsActivity extends NetworkActivity {
    static final String HOST = "host", SOURCE = "source", SOURCE_NAME = "sourceName",
            SOURCE_KIND = "sourceKind";

    private final ExecutorService listing = Executors.newSingleThreadExecutor();
    private final ExecutorService icons = Executors.newFixedThreadPool(4);
    private final Handler ui = new Handler(Looper.getMainLooper());
    private static final LruCache<String, IconStore.Entry<Bitmap>> memory =
            new LruCache<String, IconStore.Entry<Bitmap>>(8 * 1024 * 1024) {
                @Override protected int sizeOf(String key, IconStore.Entry<Bitmap> entry) {
                    return entry.image.getAllocationByteCount();
                }
            };
    private final Set<String> asked = new HashSet<>();  // UI thread, once per pending or failed icon
    private volatile boolean noIcons;
    private IconStore store;
    private int iconSize;
    private GridView grid;
    private Link.Host host;
    private String source;
    private List<Tile> apps = Collections.emptyList();
    private BaseAdapter adapter;
    private TextView status;

    private static final class Tile {
        final Proto.App app;
        final String key;

        Tile(Proto.App app, String key) {
            this.app = app;
            this.key = key;
        }
    }

    @Override
    protected void resumeContent() {
        if (grid != null) return;
        host = MainActivity.host(this, getIntent().getStringExtra(HOST));
        source = getIntent().getStringExtra(SOURCE);
        setTitle(getIntent().getStringExtra(SOURCE_NAME));
        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        col.setFitsSystemWindows(true);
        status = new TextView(this);
        status.setPadding(dp(16), dp(12), dp(16), dp(12));
        status.setText("Listing…");
        col.addView(status);
        iconSize = dp(48);
        store = new IconStore(getCacheDir());
        grid = new GridView(this);
        grid.setNumColumns(GridView.AUTO_FIT);
        grid.setColumnWidth(dp(88));
        grid.setVerticalSpacing(dp(12));
        grid.setStretchMode(GridView.STRETCH_COLUMN_WIDTH);
        adapter = new AppAdapter();
        grid.setAdapter(adapter);
        grid.setOnItemClickListener((parent, view, pos, id) -> open(apps.get(pos).app));
        col.addView(grid, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1));
        setContentView(col);
        if (host == null) {
            status.setText("That computer is no longer paired.");
            return;
        }
        listing.execute(() -> {
            try {
                byte[] list = Link.blob(this, host, source, Proto.KIND_LIST_APPS, Collections.emptyMap());
                List<Tile> found = new ArrayList<>();
                for (Proto.App app : Proto.parseAppList(list)) {
                    String key = IconStore.key(host.fingerprint, source, app.id, app.name, iconSize);
                    found.add(new Tile(app, key));
                }
                ui.post(() -> {
                    if (isDestroyed()) return;
                    apps = found;
                    status.setVisibility(found.isEmpty() ? View.VISIBLE : View.GONE);
                    status.setText("No apps.");
                    adapter.notifyDataSetChanged();
                });
            } catch (Exception e) {
                ui.post(() -> status.setText("Could not list the apps: " + e.getMessage()));
            }
        });
    }

    @Override
    protected void onDestroy() {
        listing.shutdownNow();
        icons.shutdownNow();
        super.onDestroy();
    }

    private void open(Proto.App app) {
        Intent i = new Intent(this, SessionActivity.class);
        i.putExtra(SessionActivity.HOST, host.fingerprint);
        i.putExtra(SessionActivity.SOURCE, source);
        i.putExtra(SessionActivity.KIND, getIntent().getStringExtra(SOURCE_KIND));
        i.putExtra(SessionActivity.APP, app.id);
        i.putExtra(SessionActivity.APP_NAME, app.name);
        startActivity(i);
    }

    private static Bitmap decode(byte[] png) {
        BitmapFactory.Options bounds = new BitmapFactory.Options();
        bounds.inJustDecodeBounds = true;
        BitmapFactory.decodeByteArray(png, 0, png.length, bounds);
        if (bounds.outWidth <= 0 || bounds.outHeight <= 0
                || bounds.outWidth > 512 || bounds.outHeight > 512) return null;
        return BitmapFactory.decodeByteArray(png, 0, png.length);
    }

    private void showIcon(Tile tile, IconStore.Entry<Bitmap> entry) {
        memory.put(tile.key, entry);
        // A recycled cell may now belong to another app. Only update the current binding.
        ImageView icon = grid.findViewWithTag(tile.key);
        if (icon != null) icon.setImageBitmap(entry.image);
    }

    private void loadIcon(Tile tile, IconStore.Entry<Bitmap> cached) {
        if (cached != null && cached.fresh(System.currentTimeMillis())) return;
        if (!asked.add(tile.key)) return;
        if (cached != null) {
            fetchIcon(tile);  // keep showing the old icon while refreshing it
            return;
        }
        // A few slow network requests must not hold up disk hits for the rest of the grid.
        listing.execute(() -> {
            IconStore.Entry<Bitmap> saved = store.read(tile.key, AppsActivity::decode);
            ui.post(() -> {
                if (isDestroyed()) return;
                if (saved != null) showIcon(tile, saved);
                if (saved == null || !saved.fresh(System.currentTimeMillis())) fetchIcon(tile);
                else asked.remove(tile.key);
            });
        });
    }

    private void fetchIcon(Tile tile) {
        if (noIcons) return;
        icons.execute(() -> {
            if (noIcons) return;
            try {
                Map<String, String> opts = new LinkedHashMap<>();
                opts.put("app", tile.app.id);
                opts.put("size", String.valueOf(iconSize));
                byte[] png = Link.blob(this, host, source, Proto.KIND_APP_ICON, opts);
                Bitmap b = decode(png);
                if (b != null) {
                    IconStore.Entry<Bitmap> entry = new IconStore.Entry<>(b, System.currentTimeMillis());
                    store.write(tile.key, png);
                    ui.post(() -> {
                        if (isDestroyed()) return;
                        showIcon(tile, entry);
                        asked.remove(tile.key);
                    });
                }
            } catch (java.io.EOFException e) {
                // An agent that does not know the request (an image's agent from before the phone
                // app) closes the connection: stop asking, and draw letters.
                noIcons = true;
            } catch (Exception e) {
                // One app without an icon to draw keeps its letter; the others still ask.
                if (e.getMessage() != null && e.getMessage().contains("unknown session kind"))
                    noIcons = true;
            }
        });
    }

    private Bitmap letterTile(String name) {
        int size = dp(48);
        Bitmap b = Bitmap.createBitmap(size, size, Bitmap.Config.ARGB_8888);
        Canvas c = new Canvas(b);
        Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
        p.setColor(0xFF2B6CB0);
        c.drawRoundRect(0, 0, size, size, size / 5f, size / 5f, p);
        p.setColor(0xFFFFFFFF);
        p.setTextSize(size * 0.5f);
        p.setTextAlign(Paint.Align.CENTER);
        String letter = name.isEmpty() ? "?" : name.substring(0, 1).toUpperCase();
        c.drawText(letter, size / 2f, size / 2f - (p.descent() + p.ascent()) / 2, p);
        return b;
    }

    private final class AppAdapter extends BaseAdapter {
        @Override public int getCount() { return apps.size(); }
        @Override public Object getItem(int i) { return apps.get(i); }
        @Override public long getItemId(int i) { return i; }

        @Override
        public View getView(int pos, View convert, ViewGroup parent) {
            LinearLayout cell = (LinearLayout) convert;
            if (cell == null) {
                cell = new LinearLayout(AppsActivity.this);
                cell.setOrientation(LinearLayout.VERTICAL);
                cell.setGravity(Gravity.CENTER_HORIZONTAL);
                ImageView icon = new ImageView(AppsActivity.this);
                cell.addView(icon, new LinearLayout.LayoutParams(dp(48), dp(48)));
                TextView label = new TextView(AppsActivity.this);
                label.setGravity(Gravity.CENTER_HORIZONTAL);
                label.setMaxLines(2);
                label.setTextSize(12);
                cell.addView(label);
            }
            Tile tile = apps.get(pos);
            IconStore.Entry<Bitmap> cached = memory.get(tile.key);
            ImageView icon = (ImageView) cell.getChildAt(0);
            icon.setTag(tile.key);
            icon.setImageBitmap(cached == null ? letterTile(tile.app.name) : cached.image);
            ((TextView) cell.getChildAt(1)).setText(tile.app.name);
            loadIcon(tile, cached);
            return cell;
        }
    }

    private int dp(int v) {
        return Math.round(v * getResources().getDisplayMetrics().density);
    }
}
