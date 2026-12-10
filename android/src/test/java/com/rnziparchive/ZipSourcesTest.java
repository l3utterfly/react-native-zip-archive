package com.rnziparchive;

import org.junit.Assume;
import org.junit.Rule;
import org.junit.Test;
import org.junit.rules.TemporaryFolder;

import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.ByteArrayOutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Enumeration;
import java.util.HashSet;
import java.util.List;
import java.util.Set;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertTrue;
import static org.junit.Assert.fail;

// Layla: zipSources (patches/react-native-zip-archive+9.0.2.patch), read back with java.util.zip.
public class ZipSourcesTest {
  @Rule
  public TemporaryFolder temp = new TemporaryFolder();

  private File write(File root, String name, String text) throws IOException {
    File file = new File(root, name);
    file.getParentFile().mkdirs();
    Files.write(file.toPath(), text.getBytes(StandardCharsets.UTF_8));
    return file;
  }

  private static RNZipArchiveModule.ZipSourceSpec source(File path, String name, boolean recursive, String... suffixes) {
    return new RNZipArchiveModule.ZipSourceSpec(
        path == null ? null : path.getPath(), name, recursive, suffixes.length == 0 ? null : Arrays.asList(suffixes));
  }

  private File zip(File target, double level, RNZipArchiveModule.ZipSourceSpec... sources) throws IOException {
    RNZipArchiveModule.SourcePlanner planner = new RNZipArchiveModule.SourcePlanner(target);
    for (RNZipArchiveModule.ZipSourceSpec source : sources) planner.add(source);
    RNZipArchiveModule.writeZipSources(planner, target, level, (done, total) -> {
      if (done < 0 || done > total) throw new AssertionError("bad progress");
    });
    return target;
  }

  private static String read(ZipFile zip, String name) throws IOException {
    try (InputStream in = zip.getInputStream(zip.getEntry(name))) {
      ByteArrayOutputStream out = new ByteArrayOutputStream();
      byte[] buffer = new byte[4096];
      for (int count; (count = in.read(buffer)) != -1; ) out.write(buffer, 0, count);
      return new String(out.toByteArray(), StandardCharsets.UTF_8);
    }
  }

  private static List<String> names(ZipFile zip) {
    List<String> names = new ArrayList<>();
    for (Enumeration<? extends ZipEntry> entries = zip.entries(); entries.hasMoreElements(); ) {
      names.add(entries.nextElement().getName());
    }
    return names;
  }

  @Test
  public void writesTheBackupLayoutWithFiltersAndImpliedParents() throws IOException {
    File root = temp.newFolder("sources");
    write(root, "data/database.json", "{\"chats\":[]}");
    write(root, "agents/agent.json", "{}");
    write(root, "agents/model.bin", "skip");
    write(root, "agents/sub/state.json", "skip");
    write(root, "refs/book.pdf", "pdf");
    write(root, "ws/1/node_modules/@scope/pkg/index.js", "module.exports = 1;");
    write(root, "ws/1/雪.txt", "snow");
    new File(root, "ws/1/empty").mkdirs();
    File single = write(root, "single.txt", "single");

    for (double level : new double[] {-1, 0, 9}) {
      File archive = zip(new File(temp.getRoot(), "out" + level + ".zip"), level,
          source(new File(root, "data"), "", true),
          source(new File(root, "agents"), "app-data/agents", false, ".json"),
          source(new File(root, "refs"), "app-data/references", false),
          source(new File(root, "ws"), "app-data/workspaces", true),
          source(null, "models", true),
          source(single, "extra/one.txt", true));
      try (ZipFile zip = new ZipFile(archive)) {
        List<String> names = names(zip);
        assertEquals("no duplicates", names.size(), new HashSet<>(names).size());
        Set<String> expected = new HashSet<>(Arrays.asList(
            "database.json", "app-data/", "app-data/agents/", "app-data/agents/agent.json",
            "app-data/references/", "app-data/references/book.pdf", "app-data/workspaces/",
            "app-data/workspaces/1/", "app-data/workspaces/1/empty/", "app-data/workspaces/1/node_modules/",
            "app-data/workspaces/1/node_modules/@scope/", "app-data/workspaces/1/node_modules/@scope/pkg/",
            "app-data/workspaces/1/node_modules/@scope/pkg/index.js", "app-data/workspaces/1/雪.txt",
            "models/", "extra/", "extra/one.txt"));
        assertEquals(expected, new HashSet<>(names));
        for (int i = 0; i < names.size(); i++) {
          String name = names.get(i);
          String trimmed = name.endsWith("/") ? name.substring(0, name.length() - 1) : name;
          int slash = trimmed.lastIndexOf('/');
          if (slash >= 0) assertTrue(name, names.indexOf(trimmed.substring(0, slash + 1)) < i);
        }
        assertEquals("module.exports = 1;", read(zip, "app-data/workspaces/1/node_modules/@scope/pkg/index.js"));
        assertEquals("snow", read(zip, "app-data/workspaces/1/雪.txt"));
        assertEquals("single", read(zip, "extra/one.txt"));
        assertEquals(level == 0 ? ZipEntry.STORED : ZipEntry.DEFLATED, zip.getEntry("database.json").getMethod());
      }
    }
  }

  @Test
  public void rejectsDuplicatesClashesMissingSourcesUnsafeNamesAndOutputInsideASource() throws IOException {
    File root = temp.newFolder("bad");
    File single = write(root, "single.txt", "single");
    List<RNZipArchiveModule.ZipSourceSpec[]> cases = Arrays.asList(
        new RNZipArchiveModule.ZipSourceSpec[] {source(single, "a.txt", true), source(single, "a.txt", true)},
        new RNZipArchiveModule.ZipSourceSpec[] {source(single, "models", true), source(null, "models", true)},
        new RNZipArchiveModule.ZipSourceSpec[] {source(new File(root, "missing"), "missing", true)},
        new RNZipArchiveModule.ZipSourceSpec[] {source(single, "../escape", true)},
        new RNZipArchiveModule.ZipSourceSpec[] {source(single, "/absolute", true)},
        new RNZipArchiveModule.ZipSourceSpec[] {source(single, "back\\slash", true)},
        new RNZipArchiveModule.ZipSourceSpec[] {source(null, "", true)});
    for (RNZipArchiveModule.ZipSourceSpec[] sources : cases) {
      try {
        zip(new File(temp.getRoot(), "bad.zip"), -1, sources);
        fail("expected rejection for " + sources[0].name);
      } catch (IOException expected) {
        // rejected
      }
    }
    try {
      zip(new File(root, "inside.zip"), -1, source(root, "all", true));
      fail("expected output-inside-source rejection");
    } catch (IOException expected) {
      assertTrue(expected.getMessage(), expected.getMessage().contains("outside the source folder"));
    }
  }

  @Test
  public void followsLinksAndRejectsLinkLoops() throws IOException {
    File root = temp.newFolder("links");
    File outside = temp.newFolder("outside");
    write(outside, "inner/linked.txt", "through a link");
    try {
      Files.createSymbolicLink(new File(root, "linked").toPath(), outside.toPath());
    } catch (IOException | UnsupportedOperationException error) {
      Assume.assumeNoException("symbolic links unavailable on this host", error);
    }
    File archive = zip(new File(temp.getRoot(), "links.zip"), -1, source(root, "ws", true));
    try (ZipFile zip = new ZipFile(archive)) {
      assertEquals("through a link", read(zip, "ws/linked/inner/linked.txt"));
    }
    Files.createSymbolicLink(new File(root, "loop").toPath(), root.toPath());
    try {
      zip(new File(temp.getRoot(), "loop.zip"), -1, source(root, "ws", true));
      fail("expected link loop rejection");
    } catch (IOException expected) {
      assertTrue(expected.getMessage(), expected.getMessage().contains("Link loop"));
    }
  }
}
