package org.fnvprobe;

import android.content.ContentResolver;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.database.Cursor;
import android.net.Uri;
import android.os.Handler;
import android.os.Looper;
import android.provider.DocumentsContract;
import android.provider.DocumentsContract.Document;
import android.util.Log;

import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.util.ArrayList;
import java.util.Date;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.Executors;
import java.util.concurrent.ScheduledExecutorService;
import java.util.concurrent.ScheduledFuture;
import java.util.concurrent.TimeUnit;
import java.util.function.IntConsumer;

/**
 * Copies game saves to a folder the player picked, so they outlive the app's
 * private storage. The backup only adds and updates files. It never deletes.
 */
final class SaveBackup {
    interface Listener { void report(String text); }

    private static final String FOLDER = "folder", COPIED = "copied:";
    private static final String SAVES_PARENT = "game/UserDocuments/My Games/FalloutNV";
    private static final long POLL_SECONDS = 15, SETTLE_MS = 3000;
    private static final int ACCESS = Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_WRITE_URI_PERMISSION;
    private static SaveBackup instance;

    static synchronized SaveBackup get(Context context) {
        if (instance == null) instance = new SaveBackup(context.getApplicationContext());
        return instance;
    }

    private static final class Entry {
        final String id;
        final long size;
        Entry(String id, long size) {
            this.id = id;
            this.size = size;
        }
    }

    private final Context context;
    private final ContentResolver resolver;
    private final SharedPreferences state;
    private final Handler main = new Handler(Looper.getMainLooper());
    // One thread serializes every copy, so a backup and a restore never overlap.
    private final ScheduledExecutorService worker = Executors.newSingleThreadScheduledExecutor(task -> {
        Thread thread = new Thread(task, "fnv-save-backup");
        thread.setDaemon(true);
        return thread;
    });
    private ScheduledFuture<?> poll;
    private volatile Listener listener;
    private boolean failed;

    private SaveBackup(Context context) {
        this.context = context;
        resolver = context.getContentResolver();
        state = context.getSharedPreferences("save-backup", Context.MODE_PRIVATE);
    }

    void setListener(Listener value) { listener = value; }

    void clearListener(Listener value) { if (listener == value) listener = null; }

    Uri folder() {
        String saved = state.getString(FOLDER, null);
        return saved == null ? null : Uri.parse(saved);
    }

    String folderLabel() {
        Uri tree = folder();
        if (tree == null) return null;
        String id = DocumentsContract.getTreeDocumentId(tree);
        String path = id.substring(id.indexOf(':') + 1);
        return path.isEmpty() ? id : path;
    }

    /** Pass null to turn the backup off. Files already in the old folder stay there. */
    void setFolder(Uri tree) {
        Uri previous = folder();
        if (tree != null) resolver.takePersistableUriPermission(tree, ACCESS);
        if (tree == null) state.edit().remove(FOLDER).apply();
        else state.edit().putString(FOLDER, tree.toString()).apply();
        if (previous != null && !previous.equals(tree)) {
            try {
                resolver.releasePersistableUriPermission(previous, ACCESS);
            } catch (SecurityException ignored) {}
        }
        worker.execute(() -> {
            SharedPreferences.Editor editor = state.edit();
            for (String key : state.getAll().keySet()) if (key.startsWith(COPIED)) editor.remove(key);
            editor.apply();
            failed = false;
        });
    }

    /** Reports how many saves in the folder are missing from this device, then backs up. */
    void inspect(IntConsumer missing) {
        worker.execute(() -> {
            int count = 0;
            try {
                Uri tree = folder();
                if (tree != null) count = restorable(tree).size();
            } catch (Exception error) {
                fail("Could not read the backup folder", error);
            }
            int result = count;
            main.post(() -> missing.accept(result));
            sync(false, true);
        });
    }

    void restore() {
        worker.execute(() -> {
            Uri tree = folder();
            if (tree == null) return;
            try {
                int restored = restore(tree);
                report(restored == 0 ? "Every save in the backup folder is already on this device."
                        : "Restored " + count(restored) + ".");
            } catch (Exception error) {
                fail("Restore failed", error);
            }
        });
    }

    /** Checks the folder itself, so files removed from it are copied again. */
    void verify() { worker.execute(() -> sync(false, true)); }

    void syncNow() { worker.execute(() -> sync(false, false)); }

    synchronized void startSession() {
        if (poll != null) poll.cancel(false);
        poll = worker.scheduleWithFixedDelay(() -> sync(false, false), POLL_SECONDS, POLL_SECONDS, TimeUnit.SECONDS);
    }

    /** The game has stopped writing, so every save is final. */
    synchronized void endSession() {
        if (poll != null) poll.cancel(false);
        poll = null;
        worker.execute(() -> sync(true, true));
    }

    private File savesDirectory() {
        return GameConfiguration.existingName(new File(context.getFilesDir(), SAVES_PARENT), "Saves");
    }

    private static boolean backedUp(String name) {
        return !name.isEmpty() && !name.equals(".") && !name.equals("..") && name.indexOf('/') < 0
                && name.indexOf('\\') < 0 && !name.toLowerCase(java.util.Locale.ROOT).endsWith(".tmp");
    }

    private static String signature(File file) {
        return file.length() + ":" + file.lastModified();
    }

    private static String count(int saves) {
        return saves == 1 ? "1 save" : saves + " saves";
    }

    private void sync(boolean settled, boolean verify) {
        Uri tree = folder();
        if (tree == null || failed && !verify) return;
        File[] files = savesDirectory().listFiles();
        if (files == null) return;
        try {
            Map<String, Entry> existing = verify ? list(tree) : null;
            long now = System.currentTimeMillis();
            List<File> changed = new ArrayList<>();
            for (File file : files) {
                if (!file.isFile() || !backedUp(file.getName())) continue;
                // A save modified moments ago may still be open in the game.
                if (!settled && Math.abs(now - file.lastModified()) < SETTLE_MS) continue;
                boolean current = signature(file).equals(state.getString(COPIED + file.getName(), null));
                if (current && existing != null) {
                    Entry entry = existing.get(file.getName());
                    current = entry != null && entry.size == file.length();
                }
                if (!current) changed.add(file);
            }
            failed = false;
            if (changed.isEmpty()) return;
            if (existing == null) existing = list(tree);
            int copied = 0;
            for (File file : changed) {
                String before = signature(file);
                upload(tree, existing.get(file.getName()), file);
                // A save rewritten during the copy is picked up by the next pass.
                if (!before.equals(signature(file))) continue;
                state.edit().putString(COPIED + file.getName(), before).apply();
                ++copied;
            }
            if (copied > 0) report("Backed up " + count(copied) + " at "
                    + android.text.format.DateFormat.getTimeFormat(context).format(new Date()) + ".");
        } catch (Exception error) {
            failed = true;
            fail("Save backup failed", error);
        }
    }

    private Map<String, Entry> list(Uri tree) throws IOException {
        Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, DocumentsContract.getTreeDocumentId(tree));
        String[] columns = {Document.COLUMN_DOCUMENT_ID, Document.COLUMN_DISPLAY_NAME, Document.COLUMN_SIZE,
                Document.COLUMN_MIME_TYPE};
        Map<String, Entry> entries = new HashMap<>();
        try (Cursor cursor = resolver.query(children, columns, null, null, null)) {
            if (cursor == null) throw new IOException("The folder could not be read.");
            while (cursor.moveToNext()) {
                String name = cursor.getString(1);
                if (name == null || Document.MIME_TYPE_DIR.equals(cursor.getString(3))) continue;
                entries.put(name, new Entry(cursor.getString(0), cursor.isNull(2) ? -1 : cursor.getLong(2)));
            }
        }
        return entries;
    }

    private void upload(Uri tree, Entry existing, File file) throws IOException {
        Uri target;
        if (existing != null) {
            target = DocumentsContract.buildDocumentUriUsingTree(tree, existing.id);
        } else {
            Uri parent = DocumentsContract.buildDocumentUriUsingTree(tree, DocumentsContract.getTreeDocumentId(tree));
            target = DocumentsContract.createDocument(resolver, parent, "application/octet-stream", file.getName());
            if (target == null) throw new IOException("Could not create " + file.getName() + ".");
        }
        try (InputStream in = new FileInputStream(file); OutputStream out = resolver.openOutputStream(target, "wt")) {
            if (out == null) throw new IOException("Could not write " + file.getName() + ".");
            byte[] chunk = new byte[64 * 1024];
            for (int n; (n = in.read(chunk)) != -1;) out.write(chunk, 0, n);
        }
    }

    private Map<String, Entry> restorable(Uri tree) throws IOException {
        File saves = savesDirectory();
        Map<String, Entry> missing = new HashMap<>();
        for (Map.Entry<String, Entry> entry : list(tree).entrySet()) {
            if (backedUp(entry.getKey()) && !GameConfiguration.existingName(saves, entry.getKey()).exists())
                missing.put(entry.getKey(), entry.getValue());
        }
        return missing;
    }

    /** Adds saves that are missing here. A save already on this device is never replaced. */
    private int restore(Uri tree) throws IOException {
        Map<String, Entry> missing = restorable(tree);
        if (missing.isEmpty()) return 0;
        File saves = savesDirectory();
        if (!saves.isDirectory() && !saves.mkdirs()) throw new IOException("Could not create the saves folder.");
        int restored = 0;
        for (Map.Entry<String, Entry> entry : missing.entrySet()) {
            File local = new File(saves, entry.getKey());
            File temporary = File.createTempFile("restore-", ".tmp", saves);
            try {
                Uri source = DocumentsContract.buildDocumentUriUsingTree(tree, entry.getValue().id);
                try (InputStream in = resolver.openInputStream(source)) {
                    if (in == null) throw new IOException("Could not read " + entry.getKey() + ".");
                    Files.copy(in, temporary.toPath(), StandardCopyOption.REPLACE_EXISTING);
                }
                Files.move(temporary.toPath(), local.toPath());
            } finally {
                Files.deleteIfExists(temporary.toPath());
            }
            state.edit().putString(COPIED + local.getName(), signature(local)).apply();
            ++restored;
        }
        return restored;
    }

    private void fail(String what, Exception error) {
        Log.w("FNVSaveBackup", what, error);
        report(what + ": " + error.getMessage() + " Choose the backup folder again if this continues.");
    }

    private void report(String text) {
        main.post(() -> {
            Listener current = listener;
            if (current != null) current.report(text);
        });
    }
}
