package com.rnziparchive;

import android.content.res.AssetFileDescriptor;
import android.net.Uri;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;

import com.facebook.react.bridge.Arguments;
import com.facebook.react.bridge.Promise;
import com.facebook.react.bridge.ReactApplicationContext;
import com.facebook.react.bridge.ReadableArray;
import com.facebook.react.bridge.ReadableMap;
import com.facebook.react.bridge.ReadableType;
import com.facebook.react.bridge.WritableMap;
import com.facebook.react.modules.core.DeviceEventManagerModule;

import java.io.BufferedInputStream;
import java.io.BufferedOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.PrintWriter;
import java.io.StringWriter;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

import net.lingala.zip4j.model.FileHeader;
import net.lingala.zip4j.model.ZipParameters;
import net.lingala.zip4j.model.enums.CompressionMethod;
import net.lingala.zip4j.model.enums.CompressionLevel;
import net.lingala.zip4j.model.enums.EncryptionMethod;
import net.lingala.zip4j.model.enums.AesKeyStrength;

import java.nio.charset.Charset;

public class RNZipArchiveModule extends NativeZipArchiveSpec {
  public static final String NAME = "RNZipArchive";
  private static final String TAG = RNZipArchiveModule.class.getSimpleName();

  private static final String PROGRESS_EVENT_NAME = "zipArchiveProgressEvent";
  private static final String EVENT_KEY_FILENAME = "filePath";
  private static final String EVENT_KEY_PROGRESS = "progress";

  private final ExecutorService executor = Executors.newSingleThreadExecutor(
      r -> new Thread(r, "RNZipArchiveWorker")
  );
  private final Handler mainHandler = new Handler(Looper.getMainLooper());

  public RNZipArchiveModule(ReactApplicationContext reactContext) {
    super(reactContext);
  }

  @Override
  public String getName() {
    return NAME;
  }

  @Override
  public void invalidate() {
    executor.shutdownNow();
    super.invalidate();
  }

  @Deprecated
  @SuppressWarnings({"deprecation", "removal"})
  public void onCatalystInstanceDestroy() {
    invalidate();
  }

  @Override
  public void isPasswordProtected(final String zipFilePath, final Promise promise) {
    executor.submit(() -> {
      try (net.lingala.zip4j.ZipFile zipFile = new net.lingala.zip4j.ZipFile(zipFilePath)) {
        promise.resolve(zipFile.isEncrypted());
      } catch (Exception ex) {
        promise.reject("RNZipArchiveError", String.format("Unable to check for encryption due to: %s", getStackTrace(ex)));
      }
    });
  }

  @Override
  public void unzipWithPassword(final String zipFilePath, final String destDirectory,
                                final String password, final Promise promise) {
    executor.submit(() -> {
      try (net.lingala.zip4j.ZipFile zipFile = new net.lingala.zip4j.ZipFile(zipFilePath)) {
        if (zipFile.isEncrypted()) {
          zipFile.setPassword(password.toCharArray());
        } else {
          promise.reject("RNZipArchiveError", String.format("Zip file: %s is not password protected", zipFilePath));
          return;
        }

        List<FileHeader> fileHeaderList = zipFile.getFileHeaders();
        long totalBytes = Math.max(totalUncompressedSize(fileHeaderList), 1);
        long extractedBytes = 0;

        updateProgress(0, 1, zipFilePath); // force 0%
        for (FileHeader fileHeader : fileHeaderList) {
          ZipSecurity.validateExtractPath(destDirectory, fileHeader.getFileName());

          if (!fileHeader.isDirectory()) {
            zipFile.extractFile(fileHeader, destDirectory, ZipSecurity.createExtractParameters());
            extractedBytes += Math.max(fileHeader.getUncompressedSize(), 0);
          }
          updateProgress(extractedBytes, totalBytes, zipFilePath);
        }
        updateProgress(1, 1, zipFilePath); // force 100%
        promise.resolve(destDirectory);
      } catch (Exception ex) {
        updateProgress(0, 1, zipFilePath); // force 0%
        promise.reject("RNZipArchiveError", String.format("Failed to unzip file, due to: %s", getStackTrace(ex)));
      }
    });
  }

  @Override
  public void unzip(final String zipFilePath, final String destDirectory, final String charset, final Promise promise) {
    executor.submit(() -> {
      if (zipFilePath == null) {
        promise.reject("RNZipArchiveError", "Couldn't open file null. ");
        return;
      }
      File zipFileRef = new File(zipFilePath);
      if (!zipFileRef.exists()) {
        promise.reject("RNZipArchiveError", "Couldn't open file " + zipFilePath + ". ");
        return;
      }

      try (net.lingala.zip4j.ZipFile zipFile = openZipFile(zipFilePath, charset)) {
        File destDir = new File(destDirectory);
        if (!destDir.exists()) {
          //noinspection ResultOfMethodCallIgnored
          destDir.mkdirs();
        }

        // Layla: the entry being extracted, scanning while the directory is read, and at most
        // one event per 100 ms (was one per entry: tens of thousands for a node_modules backup).
        ZipProgress progress = progressFor(zipFilePath);
        progress.update(0, "", true, 0);
        List<FileHeader> fileHeaderList = zipFile.getFileHeaders();
        long totalBytes = totalUncompressedSize(fileHeaderList);
        long extractedBytes = 0;
        final long count = fileHeaderList.size();
        progress.update(0, "", true, count);

        for (FileHeader fileHeader : fileHeaderList) {
          ZipSecurity.validateExtractPath(destDirectory, fileHeader.getFileName());
          progress.update(fraction(extractedBytes, totalBytes), fileHeader.getFileName(), false, count);

          if (!fileHeader.isDirectory()) {
            zipFile.extractFile(fileHeader, destDirectory, ZipSecurity.createExtractParameters());
            extractedBytes += Math.max(fileHeader.getUncompressedSize(), 0);
          }
        }

        progress.update(1, "", false, count); // force 100%
        promise.resolve(destDirectory);
      } catch (Exception ex) {
        updateProgress(0, 1, zipFilePath); // force 0%
        promise.reject("RNZipArchiveError", "Failed to extract file " + ex.getLocalizedMessage());
      }
    });
  }

  /**
   * Extract a zip held in the assets directory.
   * <p>
   * Note that the progress value isn't as accurate as when unzipping
   * from a file. When reading a zip from a stream, we can't
   * get accurate uncompressed sizes for files (ZipEntry#getCompressedSize() returns -1).
   * <p>
   * Instead, we compare the number of bytes extracted to the size of the compressed zip file.
   * In most cases this means the progress 'stays on' 100% for a little bit (compressedSize < uncompressed size)
   */
  @Override
  public void unzipAssets(final String assetsPath, final String destDirectory, final Promise promise) {
    executor.submit(() -> {
      InputStream assetsInputStream = null;
      AssetFileDescriptor fileDescriptor = null;
      long compressedSize;

      try {
        if (assetsPath.startsWith("content://")) {
          Uri assetUri = Uri.parse(assetsPath);
          android.content.ContentResolver contentResolver = getReactApplicationContext().getContentResolver();

          assetsInputStream = contentResolver.openInputStream(assetUri);
          fileDescriptor = contentResolver.openAssetFileDescriptor(assetUri, "r");
          compressedSize = fileDescriptor != null ? fileDescriptor.getLength() : 0;
          if (compressedSize <= 0) {
            compressedSize = 1; // avoid division by zero in progress math
          }
        } else {
          assetsInputStream = getReactApplicationContext().getAssets().open(assetsPath);
          try {
            fileDescriptor = getReactApplicationContext().getAssets().openFd(assetsPath);
            compressedSize = fileDescriptor.getLength();
          } catch (IOException fdEx) {
            // Asset is compressed in the APK; openFd() doesn't work for compressed assets.
            // Fall back to available() as a size estimate.
            compressedSize = assetsInputStream.available();
            if (compressedSize <= 0) {
              compressedSize = 1; // avoid division by zero in progress math
            }
          }
        }

        if (assetsInputStream == null) {
          promise.reject("RNZipArchiveError", String.format("Asset file `%s` could not be opened", assetsPath));
          return;
        }

        File destDir = new File(destDirectory);
        if (!destDir.exists()) {
          //noinspection ResultOfMethodCallIgnored
          destDir.mkdirs();
        }

        try (ZipInputStream zipIn = new ZipInputStream(assetsInputStream);
             BufferedInputStream bin = new BufferedInputStream(zipIn)) {

          ZipEntry entry;
          long extractedBytes = 0;
          updateProgress(extractedBytes, compressedSize, assetsPath); // force 0%

          while ((entry = zipIn.getNextEntry()) != null) {
            if (entry.isDirectory()) continue;

            Log.i("rnziparchive", "Extracting: " + entry.getName());

            ZipSecurity.validateExtractPath(destDirectory, entry.getName());

            File fout = new File(destDirectory, entry.getName());
            File parentDir = fout.getParentFile();
            if (parentDir != null && !parentDir.exists()) {
              //noinspection ResultOfMethodCallIgnored
              parentDir.mkdirs();
            }

            try (FileOutputStream out = new FileOutputStream(fout);
                 BufferedOutputStream bout = new BufferedOutputStream(out)) {
              StreamUtil.copy(bin, bout, null);
            }

            extractedBytes += entry.getCompressedSize();

            // do not let the percentage go over 99% because we want it to hit 100% only when we are sure it's finished
            if (extractedBytes > compressedSize * 0.99) extractedBytes = (long) (compressedSize * 0.99);

            updateProgress(extractedBytes, compressedSize, entry.getName());
          }

          updateProgress(compressedSize, compressedSize, assetsPath); // force 100%
        }

        promise.resolve(destDirectory);
      } catch (Exception ex) {
        Log.e(TAG, "Failed to extract asset: " + assetsPath, ex);
        updateProgress(0, 1, assetsPath); // force 0%
        promise.reject("RNZipArchiveError", ex.getMessage());
      } finally {
        if (fileDescriptor != null) {
          try {
            fileDescriptor.close();
          } catch (IOException ignored) {
          }
        }
        if (assetsInputStream != null) {
          try {
            assetsInputStream.close();
          } catch (IOException ignored) {
          }
        }
      }
    });
  }

  @Override
  public void zipFiles(final ReadableArray files, final String destDirectory, final double compressionLevel, final Promise promise) {
    final List<String> fileList;
    try {
      fileList = readableArrayToStringList(files);
    } catch (IllegalArgumentException ex) {
      promise.reject("RNZipArchiveError", "Invalid files array: " + ex.getMessage());
      return;
    }
    zip(fileList, destDirectory, compressionLevel, promise);
  }

  @Override
  public void zipFolder(final String folder, final String destFile, final double compressionLevel, final Promise promise) {
    List<String> folderAsList = new ArrayList<>();
    folderAsList.add(folder);
    zip(folderAsList, destFile, compressionLevel, promise);
  }

  @Override
  public void zipFilesWithPassword(final ReadableArray files, final String destFile, final String password,
                                   String encryptionMethod, final double compressionLevel, Promise promise) {
    final List<String> fileList;
    try {
      fileList = readableArrayToStringList(files);
    } catch (IllegalArgumentException ex) {
      promise.reject("RNZipArchiveError", "Invalid files array: " + ex.getMessage());
      return;
    }
    zipWithPassword(fileList, destFile, password, encryptionMethod, compressionLevel, promise);
  }

  @Override
  public void zipFolderWithPassword(final String folder, final String destFile, final String password,
                                    String encryptionMethod, final double compressionLevel, Promise promise) {
    List<String> folderAsList = new ArrayList<>();
    folderAsList.add(folder);
    zipWithPassword(folderAsList, destFile, password, encryptionMethod, compressionLevel, promise);
  }

  private void zipWithPassword(final List<String> filesOrDirectory, final String destFile, final String password,
                               String encryptionMethod, final double compressionLevel, Promise promise) {
    try {
      ZipParameters parameters = buildZipParameters(compressionLevel);

      if (password == null || password.isEmpty()) {
        promise.reject("RNZipArchiveError", "Password is empty");
        return;
      }

      parameters.setEncryptFiles(true);
      String[] encParts = encryptionMethod.split("-");

      if (encParts[0].equals("AES")) {
        parameters.setEncryptionMethod(EncryptionMethod.AES);
        if (encParts[1].equals("128")) {
          parameters.setAesKeyStrength(AesKeyStrength.KEY_STRENGTH_128);
        } else if (encParts[1].equals("256")) {
          parameters.setAesKeyStrength(AesKeyStrength.KEY_STRENGTH_256);
        } else {
          parameters.setAesKeyStrength(AesKeyStrength.KEY_STRENGTH_128);
        }
      } else if ("STANDARD".equals(encryptionMethod)) {
        parameters.setEncryptionMethod(EncryptionMethod.ZIP_STANDARD_VARIANT_STRONG);
        Log.d(TAG, "Standard Encryption");
      } else {
        parameters.setEncryptionMethod(EncryptionMethod.ZIP_STANDARD);
        Log.d(TAG, "Encryption type not supported default to Standard Encryption");
      }

      processZip(filesOrDirectory, destFile, parameters, promise, password.toCharArray());
    } catch (Exception ex) {
      promise.reject("RNZipArchiveError", ex.getMessage());
    }
  }

  private void zip(final List<String> filesOrDirectory, final String destFile, final double compressionLevel, final Promise promise) {
    try {
      ZipParameters parameters = buildZipParameters(compressionLevel);
      processZip(filesOrDirectory, destFile, parameters, promise, null);
    } catch (Exception ex) {
      promise.reject("RNZipArchiveError", ex.getMessage());
    }
  }

  private void processZip(final List<String> entries, final String destFile, final ZipParameters parameters, final Promise promise, final char[] password) {
    executor.submit(() -> {
      try (net.lingala.zip4j.ZipFile zipFile = password != null
          ? new net.lingala.zip4j.ZipFile(destFile, password)
          : new net.lingala.zip4j.ZipFile(destFile)) {

        updateProgress(0, 100, destFile);

        int totalFiles = 0;
        int fileCounter = 0;

        for (int i = 0; i < entries.size(); i++) {
          File f = new File(entries.get(i));

          if (f.exists()) {
            if (f.isDirectory()) {
              File[] listFiles = f.listFiles();
              List<File> files = listFiles != null ? Arrays.asList(listFiles) : new ArrayList<File>();

              totalFiles += files.size();
              for (int j = 0; j < files.size(); j++) {
                if (files.get(j).isDirectory()) {
                  zipFile.addFolder(files.get(j), parameters);
                } else {
                  zipFile.addFile(files.get(j), parameters);
                }
                fileCounter += 1;
                updateProgress(fileCounter, totalFiles, destFile);
              }

            } else {
              totalFiles += 1;
              zipFile.addFile(f, parameters);
              fileCounter += 1;
              updateProgress(fileCounter, totalFiles, destFile);
            }
          } else {
            promise.reject("RNZipArchiveError", "File or folder does not exist");
            return;
          }
        }
      } catch (Exception ex) {
        promise.reject("RNZipArchiveError", ex.getMessage());
        return;
      }
      updateProgress(1, 1, destFile); // force 100%
      promise.resolve(destFile);
    });
  }

  // ---- Layla: zipSources (patches/react-native-zip-archive+9.0.2.patch) ----
  // Streams several files/directories into one archive, so callers need not copy them
  // into a staging folder first. Semantics match index.d.ts `ZipSource` and the Windows
  // engine: implied, de-duplicated parent directories; duplicate files fail; symbolic
  // links are followed, but a directory link back to one of its ancestors fails.

  static final class ZipSourceSpec {
    final String path; // null: only an empty directory entry called `name`
    final String name;
    final boolean recursive;
    final List<String> suffixes; // null: every file

    ZipSourceSpec(String path, String name, boolean recursive, List<String> suffixes) {
      this.path = path;
      this.name = name;
      this.recursive = recursive;
      this.suffixes = suffixes;
    }
  }

  static final class PlannedEntry {
    final String name;
    final File file; // null for a directory entry
    final long size;

    PlannedEntry(String name, File file, long size) {
      this.name = name;
      this.file = file;
      this.size = size;
    }
  }

  static List<ZipSourceSpec> parseZipSources(ReadableArray sources) {
    List<ZipSourceSpec> result = new ArrayList<>();
    for (int i = 0; i < sources.size(); i++) {
      if (sources.getType(i) != ReadableType.Map) {
        throw new IllegalArgumentException("ZIP source " + i + " is not an object");
      }
      ReadableMap source = sources.getMap(i);
      if (source == null
          || !source.hasKey("name") || source.getType("name") != ReadableType.String
          || !source.hasKey("path")
          || (source.getType("path") != ReadableType.Null && source.getType("path") != ReadableType.String)
          || !source.hasKey("recursive") || source.getType("recursive") != ReadableType.Boolean
          || !source.hasKey("suffixes")
          || (source.getType("suffixes") != ReadableType.Null && source.getType("suffixes") != ReadableType.Array)) {
        throw new IllegalArgumentException(
            "Each ZIP source needs name, path (string|null), recursive and suffixes (string[]|null)");
      }
      List<String> suffixes = null;
      if (source.getType("suffixes") == ReadableType.Array) {
        suffixes = readableArrayToStringList(source.getArray("suffixes"));
      }
      result.add(new ZipSourceSpec(
          source.getType("path") == ReadableType.Null ? null : source.getString("path"),
          source.getString("name"),
          source.getBoolean("recursive"),
          suffixes));
    }
    return result;
  }

  private static void checkZipComponent(String component, String name) throws IOException {
    // Backslashes would become separators when the archive is restored on Windows.
    if (component.isEmpty() || component.equals(".") || component.equals("..")
        || component.indexOf('\\') >= 0 || component.indexOf('\0') >= 0) {
      throw new IOException("Invalid ZIP entry name: " + name);
    }
  }

  private static void checkZipName(String name) throws IOException {
    if (name.startsWith("/") || name.endsWith("/")) throw new IOException("Invalid ZIP entry name: " + name);
    for (String component : name.split("/", -1)) checkZipComponent(component, name);
  }

  static final class SourcePlanner {
    final List<PlannedEntry> entries = new ArrayList<>();
    final Map<String, Boolean> names = new HashMap<>(); // name -> is directory
    final String destination;
    final ZipProgress progress;
    long total = 0;

    SourcePlanner(File destination) throws IOException {
      this(destination, (fraction, entry, scanning, count) -> {});
    }

    // `progress` hears every entry found (scanning), so it should be a ThrottledProgress.
    SourcePlanner(File destination, ZipProgress progress) throws IOException {
      this.progress = progress;
      File parent = destination.getAbsoluteFile().getParentFile();
      this.destination = parent != null && parent.exists()
          ? new File(realPath(parent), destination.getName()).getPath()
          : destination.getAbsolutePath();
    }

    // Resolves symbolic links (File.getCanonicalPath does not on every JVM). Needs API 26.
    static String realPath(File file) throws IOException {
      return file.toPath().toRealPath().toString();
    }

    void addDirectory(String name) throws IOException {
      if (name.isEmpty()) return;
      Boolean directory = names.get(name);
      if (directory != null) {
        if (!directory) throw new IOException("ZIP entry is both a file and a directory: " + name);
        return;
      }
      addParents(name);
      names.put(name, true);
      entries.add(new PlannedEntry(name, null, 0));
      progress.update(0, name, true, entries.size());
    }

    void addParents(String name) throws IOException {
      for (int slash = name.indexOf('/'); slash >= 0; slash = name.indexOf('/', slash + 1)) {
        addDirectory(name.substring(0, slash));
      }
    }

    void addFile(String name, File file) throws IOException {
      addParents(name);
      if (names.containsKey(name)) throw new IOException("Duplicate ZIP entry: " + name);
      names.put(name, false);
      long size = file.length();
      total += size;
      entries.add(new PlannedEntry(name, file, size));
      progress.update(0, name, true, entries.size());
    }

    static boolean matches(ZipSourceSpec source, String name) {
      if (source.suffixes == null) return true;
      for (String suffix : source.suffixes) {
        if (name.endsWith(suffix)) return true;
      }
      return false;
    }

    void add(ZipSourceSpec source) throws IOException {
      if (!source.name.isEmpty()) checkZipName(source.name);
      if (source.path == null) {
        if (source.name.isEmpty()) throw new IOException("An empty ZIP directory needs a name");
        addDirectory(source.name);
        return;
      }
      File file = new File(source.path);
      if (file.isDirectory()) {
        addDirectory(source.name);
        List<String> ancestors = new ArrayList<>();
        ancestors.add(realPath(file));
        walk(file, source.name, source, ancestors);
      } else if (file.isFile()) {
        if (source.name.isEmpty()) throw new IOException("A ZIP file source needs a name");
        if (realPath(file).equals(destination)) {
          throw new IOException("ZIP destination must not be one of its sources");
        }
        addFile(source.name, file);
      } else {
        throw new IOException((file.exists() ? "Unsupported ZIP source: " : "ZIP source does not exist: ")
            + source.path);
      }
    }

    void walk(File directory, String prefix, ZipSourceSpec source, List<String> ancestors) throws IOException {
      if (Thread.currentThread().isInterrupted()) throw new IOException("ZIP operation cancelled");
      String canonical = ancestors.get(ancestors.size() - 1);
      if (destination.equals(canonical) || destination.startsWith(canonical + File.separator)) {
        throw new IOException("ZIP destination must be outside the source folder");
      }
      String[] children = directory.list();
      if (children == null) throw new IOException("Cannot list " + directory);
      Arrays.sort(children);
      for (String child : children) {
        checkZipComponent(child, child);
        String entry = prefix.isEmpty() ? child : prefix + "/" + child;
        File file = new File(directory, child);
        // isDirectory/isFile follow symbolic links, like the RNFS copy this replaces.
        if (file.isDirectory()) {
          if (!source.recursive) continue;
          String target = realPath(file);
          if (ancestors.contains(target)) throw new IOException("Link loop in ZIP source: " + file);
          addDirectory(entry);
          ancestors.add(target);
          walk(file, entry, source, ancestors);
          ancestors.remove(ancestors.size() - 1);
        } else if (file.isFile()) {
          if (matches(source, child)) addFile(entry, file);
        } else {
          throw new IOException((file.exists() ? "Unsupported ZIP source entry: " : "Broken link in ZIP source: ")
              + file);
        }
      }
    }
  }

  @Override
  public void zipSources(final ReadableArray sources, final String destFile, final double compressionLevel,
                         final Promise promise) {
    final List<ZipSourceSpec> specs;
    try {
      if (compressionLevel != -1
          && (compressionLevel < 0 || compressionLevel > 9 || compressionLevel != Math.floor(compressionLevel))) {
        throw new IllegalArgumentException("Compression level must be -1 or 0..9");
      }
      specs = parseZipSources(sources);
    } catch (IllegalArgumentException ex) {
      promise.reject("RNZipArchiveError", ex.getMessage());
      return;
    }
    executor.submit(() -> {
      final File destination = new File(destFile).getAbsoluteFile();
      File temporary = null;
      try {
        ZipProgress progress = progressFor(destFile);
        progress.update(0, "", true, 0);
        SourcePlanner planner = new SourcePlanner(destination, progress);
        for (ZipSourceSpec spec : specs) planner.add(spec);
        File parent = destination.getParentFile();
        if (parent != null && !parent.isDirectory() && !parent.mkdirs()) {
          throw new IOException("Cannot create " + parent);
        }
        temporary = File.createTempFile(".layla-zip-", ".tmp", parent);
        writeZipSources(planner, temporary, compressionLevel, progress);
        // rename(2) replaces an existing destination atomically.
        if (!temporary.renameTo(destination)) throw new IOException("Cannot replace " + destFile);
        temporary = null;
        progress.update(1, "", false, planner.entries.size());
      } catch (Exception ex) {
        promise.reject("RNZipArchiveError", ex.getMessage());
        return;
      } finally {
        if (temporary != null && !temporary.delete()) Log.w(TAG, "Cannot delete " + temporary);
      }
      promise.resolve(destFile);
    });
  }

  // What unzip and zipSources are doing; the same fields as the Windows engine's Update.
  interface ZipProgress {
    // fraction: share of bytes written or extracted, 0..1 (0 while scanning). entry: '/'-separated
    // archive name being processed, or just found while scanning; "" for none. scanning: still
    // listing the work. count: entries found so far while scanning, the final count afterwards.
    void update(double fraction, String entry, boolean scanning, long count);
  }

  // Below 1 until the operation really ends, so only the final report counts as complete.
  static double fraction(long done, long total) {
    return total > 0 ? Math.min(0.999, (double) done / (double) total) : 0;
  }

  // Passes on at most one report per interval, plus the switch from scanning and the final 100 %:
  // callers report every chunk and every entry, and each event is a bridge call.
  static final class ThrottledProgress implements ZipProgress {
    private final ZipProgress sink;
    private final long intervalNanos;
    private long lastTime;
    private boolean emitted, lastScanning, finished;

    ThrottledProgress(ZipProgress sink, long intervalMillis) {
      this.sink = sink;
      this.intervalNanos = intervalMillis * 1_000_000L;
    }

    @Override
    public void update(double fraction, String entry, boolean scanning, long count) {
      long now = System.nanoTime();
      boolean complete = fraction >= 1 && !scanning;
      if (finished || (emitted && scanning == lastScanning && !complete && now - lastTime < intervalNanos)) return;
      lastTime = now;
      emitted = true;
      lastScanning = scanning;
      finished = complete;
      sink.update(fraction, entry, scanning, count);
    }
  }

  private ZipProgress progressFor(String archive) {
    return new ThrottledProgress((fraction, entry, scanning, count) -> {
      final WritableMap map = Arguments.createMap();
      map.putString(EVENT_KEY_FILENAME, archive); // upstream meaning on Android: the archive
      map.putDouble(EVENT_KEY_PROGRESS, fraction);
      map.putString("archive", archive);
      map.putString("entry", entry);
      map.putBoolean("scanning", scanning);
      map.putDouble("entries", count);
      emit(map);
    }, 100);
  }

  static void writeZipSources(SourcePlanner planner, File temporary, double compressionLevel, ZipProgress progress)
      throws IOException {
    final byte[] buffer = new byte[256 * 1024];
    long done = 0;
    final long count = planner.entries.size();
    try (net.lingala.zip4j.io.outputstream.ZipOutputStream out = new net.lingala.zip4j.io.outputstream.ZipOutputStream(
        new BufferedOutputStream(new FileOutputStream(temporary), 256 * 1024))) {
      for (PlannedEntry entry : planner.entries) {
        if (Thread.currentThread().isInterrupted()) throw new IOException("ZIP operation cancelled");
        progress.update(fraction(done, planner.total), entry.name, false, count);
        ZipParameters parameters = new ZipParameters();
        if (entry.file == null) {
          parameters.setFileNameInZip(entry.name + "/");
          parameters.setCompressionMethod(CompressionMethod.STORE);
          parameters.setEntrySize(0);
          out.putNextEntry(parameters);
          out.closeEntry();
          continue;
        }
        parameters.setFileNameInZip(entry.name);
        parameters.setLastModifiedFileTime(entry.file.lastModified());
        // Like zip4j's own addFile: a known size lets it write ZIP64 headers for >4 GiB models.
        parameters.setEntrySize(entry.size);
        if (compressionLevel == 0) {
          parameters.setCompressionMethod(CompressionMethod.STORE);
        } else {
          parameters.setCompressionMethod(CompressionMethod.DEFLATE);
          parameters.setCompressionLevel(getCompressionLevel(compressionLevel));
        }
        out.putNextEntry(parameters);
        long size = 0;
        try (InputStream in = new FileInputStream(entry.file)) {
          for (int read; (read = in.read(buffer)) != -1; ) {
            out.write(buffer, 0, read);
            size += read;
            done += read;
            progress.update(fraction(done, planner.total), entry.name, false, count);
          }
        }
        if (size != entry.size) {
          throw new IOException("Source changed while creating ZIP archive: " + entry.file);
        }
        out.closeEntry();
      }
    }
  }

  @Override
  public void getUncompressedSize(String zipFilePath, String charset, final Promise promise) {
    executor.submit(() -> {
      try {
        long totalSize = getUncompressedSize(zipFilePath, charset);
        if (totalSize == -1) {
          promise.reject("RNZipArchiveError", "Failed to get uncompressed size");
        } else {
          promise.resolve((double) totalSize);
        }
      } catch (Exception e) {
        promise.reject("RNZipArchiveError", "Failed to get uncompressed size: " + e.getMessage());
      }
    });
  }

  /**
   * Return the uncompressed size of the ZipFile (only works for files on disk, not in assets)
   *
   * @return -1 on failure
   */
  private long getUncompressedSize(String zipFilePath, String charset) {
    try (net.lingala.zip4j.ZipFile zipFile = openZipFile(zipFilePath, charset)) {
      return totalUncompressedSize(zipFile.getFileHeaders());
    } catch (Exception ignored) {
      return -1;
    }
  }

  /**
   * Sum the uncompressed sizes of the given entries, skipping entries whose size is unknown (-1).
   */
  private static long totalUncompressedSize(List<FileHeader> fileHeaders) {
    long totalSize = 0;
    for (FileHeader fileHeader : fileHeaders) {
      long size = fileHeader.getUncompressedSize();
      if (size > 0) {
        totalSize += size;
      }
    }
    return totalSize;
  }

  private net.lingala.zip4j.ZipFile openZipFile(String zipFilePath, String charset) {
    net.lingala.zip4j.ZipFile zipFile = new net.lingala.zip4j.ZipFile(zipFilePath);
    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.N && charset != null) {
      zipFile.setCharset(Charset.forName(charset));
    }
    return zipFile;
  }

  private ZipParameters buildZipParameters(double compressionLevel) {
    ZipParameters parameters = new ZipParameters();
    parameters.setCompressionMethod(CompressionMethod.DEFLATE);
    parameters.setCompressionLevel(getCompressionLevel(compressionLevel));
    return parameters;
  }

  private static CompressionLevel getCompressionLevel(double compressionLevel) {
    if (compressionLevel == -1) {
      return CompressionLevel.NORMAL;
    } else if (compressionLevel == 0) {
      return CompressionLevel.NO_COMPRESSION;
    } else if (compressionLevel == 1) {
      return CompressionLevel.FASTEST;
    } else if (compressionLevel == 2) {
      return CompressionLevel.FASTER;
    } else if (compressionLevel == 3) {
      return CompressionLevel.FAST;
    } else if (compressionLevel == 4) {
      return CompressionLevel.MEDIUM_FAST;
    } else if (compressionLevel == 5) {
      return CompressionLevel.NORMAL;
    } else if (compressionLevel == 6) {
      return CompressionLevel.HIGHER;
    } else if (compressionLevel == 7) {
      return CompressionLevel.MAXIMUM;
    } else if (compressionLevel == 8) {
      return CompressionLevel.PRE_ULTRA;
    } else if (compressionLevel == 9) {
      return CompressionLevel.ULTRA;
    } else {
      Log.w(TAG, "Unsupported compression level: " + compressionLevel + ", defaulting to NORMAL (5)");
      return CompressionLevel.NORMAL;
    }
  }

  /**
   * Convert a JS string array to a Java list, rejecting non-string elements instead of
   * crashing the caller with an unchecked native type exception.
   *
   * @throws IllegalArgumentException if an element is not a string
   */
  static List<String> readableArrayToStringList(ReadableArray array) {
    List<String> result = new ArrayList<>();
    for (int i = 0; i < array.size(); i++) {
      if (array.getType(i) != ReadableType.String) {
        throw new IllegalArgumentException(
            "expected string at index " + i + " but got " + array.getType(i));
      }
      result.add(array.getString(i));
    }
    return result;
  }

  protected void updateProgress(long extractedBytes, long totalSize, String zipFilePath) {
    // Ensure progress can't overflow 1
    final double progress = Math.min((double) extractedBytes / (double) totalSize, 1);
    Log.d(TAG, String.format("updateProgress: %.0f%%", progress * 100));

    final WritableMap map = Arguments.createMap();
    map.putString(EVENT_KEY_FILENAME, zipFilePath);
    map.putDouble(EVENT_KEY_PROGRESS, progress);
    emit(map);
  }

  private void emit(WritableMap map) {
    mainHandler.post(() -> {
      ReactApplicationContext context = getReactApplicationContext();
      if (context != null && context.hasActiveCatalystInstance()) {
        context.getJSModule(DeviceEventManagerModule.RCTDeviceEventEmitter.class)
            .emit(PROGRESS_EVENT_NAME, map);
      }
    });
  }

  /**
   * Returns the exception stack trace as a string
   */
  private String getStackTrace(Exception e) {
    StringWriter sw = new StringWriter();
    PrintWriter pw = new PrintWriter(sw);
    e.printStackTrace(pw);
    return sw.toString();
  }

  @Override
  public void addListener(String eventName) {
    // Keep: Required for RN built in Event Emitter Calls.
  }

  @Override
  public void removeListeners(double count) {
    // Keep: Required for RN built in Event Emitter Calls.
  }
}
