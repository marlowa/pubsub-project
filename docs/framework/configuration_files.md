# Configuration files, and refusing unknown keys {#configuration_files}

**Status: every C++ component refuses to start when a file it reads holds a setting that nothing reads (sections 1 to 3).
Reporting every problem at once (section 4) is done by the `[external_messaging]` section only; every other loader stops at the
first problem it finds. The same refusal for the files the Python scripts read (section 5) is design, not implemented.**

This document applies to every TOML file the venue reads: the configuration of each C++ component,
and the files the Python scripts in `scripts/` read, such as the environment files under
`environments/`.

---

## 1. How a component reads its configuration

Each C++ component has a loader, for example `MatchingEnginePublisherConfigurationLoader`. The
loader creates one `pubsub_itc_fw::TomlConfiguration` object, loads the component's file into it,
and reads each key into a structure that the component then uses. Keys are named by their full
dotted path, such as `ha.peer_port`. An entry in an array of tables is named with an index, such as
`credential[0].comp_id`.

Sections that several components share are read by shared loaders, such as
`MetricsConfigurationLoader` and `LoggingConfigurationLoader`. The component's loader passes its
`TomlConfiguration` object to each of them, so every key in the file is read through that one
object.

A component that reads a second file uses a second object for it. The authentication service does so for its credentials file,
and the drop copy gateway for its file of sessions. The check in section 3 is run on each object separately.

All reading happens while the configuration is loaded. Each loader returns a filled structure, and
nothing reads the file afterwards.

---

## 2. What the check prevents

Without a check, a key that no loader reads goes unnoticed. A mistyped name usually also leaves the real setting missing, and
since every setting is required, that alone stops the component. But a key mistyped in a file that also has the right name, a key
the component no longer reads, and a key copied from another component's file, where it had a meaning, would all be ignored
without a word. An operator who changed one would see no effect, and nothing would point back to the file.

---

## 3. What is read is recorded, and what is not read is refused

### 3.1 The mechanism

`TomlConfiguration` records the full name of every key that any loader reads. When loading is complete, the component's loader
calls `refuse_unread_keys`, which lists every key present in the file that is not in that record. If the list is not empty, the
component refuses to start, and the error names the file and every such key:

```
MatchingEngineConfigurationLoader: etc/matching_engine/matching_engine_primary.toml: settings that nothing reads, which may be misspelt: reactor.cpu_pining_enabled
```

"Reads" here means any lookup of a key that is present, whether the loader then uses the value or
not. A lookup of a key that is absent records nothing, because there is nothing in the file to
account for.

### 3.2 Why the record of reads, and not a list of known keys

The obvious alternative is for each loader to declare a list of the keys it knows, and to check the
file against that list. That writes every key's name twice: once in the list, and once where the
key is read. The two copies drift apart. The dangerous drift is a name that stays in the list after
the code stops reading the key: the file is then accepted, and the key silently ignored, which is
exactly the fault the check exists to prevent.

With a record of reads, the reads themselves define which keys are known. There is no second copy
to keep in step with the code.

### 3.3 When the check runs

The component's own loader runs the check once, at the very end, after every shared loader has run.
All the loaders share one `TomlConfiguration` object, so a key read by `MetricsConfigurationLoader`
counts as read, although the component's loader never touched it itself. A check run earlier would
report keys that a shared loader had not yet reached.

### 3.4 Keys that are present on purpose but not read

Some keys are legitimately present in a file but not read in a particular configuration:

- the high availability keys, when high availability is switched off;
- a section for an alternative that was not chosen, such as the Pulsar section of a program whose
  configuration selects Kafka;
- the rest of an optional section whose loader stops early because the section is switched off.

The loader must say so explicitly. It declares the section or key, and the reason, for example:

```
ha: ha.enabled is false
external_messaging.pulsar: system is kafka
```

Each such declaration is logged at Info when the component starts, on a line beginning "Configuration: not used:", so the log
shows what was ignored and why. Nothing is ignored without a stated reason. A declaration covers the named key, or
every key under the named section.

### 3.5 The one rule this depends on

All reading must happen while the configuration is loaded. A key read later, on some other code
path, would be reported as unknown although the component does use it. Section 1 describes this as
how the loaders work. It is recorded here because the check depends on it.

---

## 4. Reporting every problem at once

The loaders stop at the first problem, by throwing `ConfigurationException`, except that every unread setting is named together.
An operator with three mistakes of other kinds in a file fixes them one restart at a time. Only the loader of the
`[external_messaging]` section reports all of its problems together.

In the design, every loader will collect problems as they go: missing keys, values of the wrong type,
values out of range, files that do not exist. At the end, the unknown keys are added to the same
collection, and every problem is reported together before the component refuses to start. A problem
that makes further checking meaningless, such as a file that cannot be parsed at all, is still
reported alone.

---

## 5. The files the Python scripts read

The same principle applies to the TOML files read by the scripts in `scripts/`, such as
`deploy.py` and `devenv.py`. Python's `tomllib` returns an ordinary dictionary. The scripts will read
it through a small wrapper that records each key looked up and reports the keys never looked up, in
the same form as section 3.1, with the same explicit declarations for keys present on purpose.

The environment files under `environments/` are a special case, because most of their values are
not read by a script directly. They are substituted into the `${...}` placeholders of the
component templates. An environment that starts from `dev.toml` is refused if it gives a setting that `dev.toml` does not have
([how the files are combined](../orientation/running.md#environment_files)). `deploy.py` also refuses to write a configuration that still contains a
placeholder with no value. The opposite direction is not checked: a value defined in an environment
file that no template uses. Such a value is most often a mistyped name, and the placeholder it was
meant for is then reported as undefined, so the mistake is already caught from that side. A value
that no template uses at all is reported as a warning, because it is a leftover that no longer
affects anything.

---

## 6. Testing the check

Each component's loader has these tests, built from the shared checks in
`libraries/pubsub_itc_fw/tests_common/include/pubsub_itc_fw/tests_common/SettingsNotUsedChecks.hpp`:

- a complete file with every switch on is accepted, so every setting in it is read;
- for each switch, a complete file with that switch off is accepted, and every setting that then has no effect is reported as
  not used;
- a file with a misspelt setting beside the right one is refused, and the refusal names the misspelt one.

A component that gains a setting which has no effect while something is switched off must declare it, and add its name to its
test. The files a deployment writes are checked by the components themselves, each time the venue starts.
