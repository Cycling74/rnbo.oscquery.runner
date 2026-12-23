# RNBO Runner Changes

* *current*
    * buffer saves are much faster: the copy out of the audio thread now runs every process callback and scales with spare DSP time, backing off under load and after xruns. Save requests are no longer dropped when the request queue is full, and two saves of the same buffer no longer share one callback. See [issue 21](https://github.com/Cycling74/rnbo.oscquery.runner/issues/21)
    * improved OSC listener performance under heavy MIDI traffic. Added per-listener `include` and `exclude` filters and rate-limited warnings for send failures.
    * bugfix: recordings and dataref saves now fall back to copy-and-delete when temporary storage and the destination are on different filesystems. Audio saves use unique temporary names and check writes and close the file before moving it.
    * changed the default `temp_dir` to `~/.cache/rnbooscquery/tmp`, replacing the `/tmp`/`TMPDIR` default. Explicit `temp_dir` overrides remain supported. The default directory is cleaned on server startup when no other runner is using it; custom directories are left untouched.
    * bugfix: database restore backs up the live database before teardown and atomically replaces the database file with a fresh inode. Backup or file replacement failure cancels the restore while leaving the current database and instances running.
    * jack_transport_link updates
        * thread thru link audio config, sets save their Link Audio arrangement
        * communicate to/from jack_transport_link with OSC
    * fixed: a JACK port could come up carrying metadata left behind by the previous port at
      that index. Port UUIDs are a function of the port index and the server's metadata
      database only gets deleted on an orderly shutdown, so after a kill, a crash or a power
      cut, the next port to land on that index read back the previous occupant's properties —
      seen on a Move as `rnbo-record:in1`/`in2` coming up with a Link Audio send's slot key,
      which made the runner panel treat the record sink as a Link Audio device. Each port's
      properties are now cleared as it is registered, before we write our own.
    * added support for getting/setting the transport time signature
    * added indication of current transport bar and beat
    * fixed `ACCESS` flag for initial graph OSCQuery - thanks @j3threejay
    * improved set `dirty` detection
    * fixed MIDI port aliases missing 2nd alias
    * sets now save and restore each device's preset program-change MIDI channel
    * MIDI connections are restored when a device is unplugged and replugged, and sets wait for MIDI devices that are missing when they load
        * devices are identified by USB serial or socket rather than by port number; identical devices are most reliably told apart in raw MIDI mode
    * applying audio settings keeps the current set, its name, its `dirty` state and its connections
    * for RNBO 1.4.6 and older the only app beta is `beta.0` and the runner reports its version without the `~beta.0`, so older Max clients can handle it
* *1.4.6-9*
    * same runner changes as `1.4.5-9`
* *1.4.5-9*
    * fix bug where [graph save as loses param views](https://github.com/Cycling74/rnbo.oscquery.runner/issues/7)
        * was actually copying the views but not their content
* *1.4.4-8*
    * update build infrastructure to fix armv7 based builds
        * was incorrectly calling the arch `arm` instead of `armv7`, that broke cloud compiler builds
* *1.4.4-7*
    * update build infrastructure to allow for github based builds
* *1.4.4-6*
    * bugfix: restore clearing out dataref mapping thru sending an empty string
    * bugfix: rounding error with enumerated params [ticket](https://github.com/Cycling74/rnbo.move.control/issues/16)
    * added `/rnbo/sets` OSCQuery endpoint that includes graph set `uuid`s for use in package collision detection
    * relaxed rnbo version requirements
        * `1.4.3` and later will just have to match major.minor, calling this the compatibility version
            * for `versions >= 1.4.3 and < 1.5.0` that compatibility version is `1.4.3`
            * for `versions >= 1.5.0` the compatibility version is `major.minor.0`
        * reduces needs for migrations
        * using this for package installation version matching
        * added OSC endpoints for patcher versions
            * the rnbo version the patcher was built with: `/rnbo/patchers/<PATCHER NAME>/rnbo_version`
            * the rnbo compatibility version for the patcher: `/rnbo/patchers/<PATCHER NAME>/rnbo_compatibility_version`
        * added OSC endpoints for the current compatibility version: `/rnbo/info/rnbo_compatibility_version`
        * `/rnbo/info/update/migration_available` is now based on compatibility version
    * added optional device midi input filtering
        * OSCQuery endpoint: `/rnbo/inst/<INSTANCE ID>/config/midi_input_channel`
            * set to "all" (default) for no filtering
            * set to "1" to only accept messages on channel 1
            * any realtime or non channel based messages should always get thru
    * fixed bug where `set_preset` config for instance wasn't persisting with graph
    * expanded ability to read from / write to various runner OSC endpoints with patcher exports via inport, outport, param
    * added the concept of `Param Views`
        * these are sorted collections of parameters that can span multiple devices
        * they are associated with graphs
    * added package creation and installation commands
        * these can create `.rnbopack` files (which are just tar files) that can be installed on other people's devices
        * packages can be `all` of your content, a specific `set` (aka graph) or a `patcher`
            * there are options
                * `include_presets`: boolean (default true)
                * `include_datafiles`: boolean (default true)
                * `include_views`: boolean (default true) - param views
                * `include_binaries`: boolean (default true) - param views
                * `rnbo_version`: string (defaults to the version running on the device) - optional get data from earlier versions
    * Added `uuid` for patchers and sets (aka graphs)
        * initial `uuid` is deterministic based on `name`, `created_at` and the name of the table that they're in
        * new saves of patchers and graphs get new random `uuid`
        * package exports include `uuid`
        * package installation should maintain `uuid` values
            * package install now skips installing when existing content with matching `uuid` exists
            * package install now has 2 optional params `skip_patchers` and `skip_sets`
                * these are both lists of strings tell the installer to not install items from the package with those names
        * an open question is, should saving presets, param views, etc change the `uuid` of a graph or patcher?
    * package installation command also has new `force` boolean parameter that will ignore any collisions and force installation
    * added `VACUUM` to db on startup
    * updated dataref loading, can now load from subdirectories
    * added optional configuration to put recordings in a separate directory, `recording_dir`
    * transport
        * you can now alter transport parameters (tempo, start stop state, location) even while not syncing
        * with the latest `jack_transport_link` you should now get link peer count and a new option to toggle syncing transport to link or not
    * param OSCQuery
        * added unit name, may be empty, re #12
    * add commandline option to not load inital graph on startup: `--delay-start`
        * new OSCQuery endpoint: `/rnbo/inst/control/sets/load/initial`
            * allows for delayed start, triggered with OSC
    * added indexes to presets and graph presets
        * there are a variety of new preset endpoints related to the indexes
    * added new instance configuration to opt in/out of graph presets: `/rnbo/inst/<INSTANCE ID>/config/set_preset`
        * this way you can have some devices in your graph that don't change when you load graph presets
