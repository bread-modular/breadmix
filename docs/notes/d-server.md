# Phase d: server, JSON, sessions

Where things are:

```
src/json/      json_read.c (parser), json_write.c (writer), utf8.c
src/session/   session_file.c (session.json), session_list.c (listings),
               model_json.c (JSON shapes shared with the protocol)
src/server/    server.c (thread, broadcasts, meters, status), conn.c (one
               connection), commands.c, messages.c, meter_frame.c, ws.c,
               http.c, sha1.c, base64.c
tests/         test_json, test_sha1, test_base64, test_ws, test_http,
               test_server_meter, test_session, test_server (in process),
               os/posix/test_session_kill, os/posix/test_breadmixd (the
               daemon from outside), bm_test_ws.h (the client they use)
```

## Things the next phase should know

- **One consumer.** The server thread is the only caller of `bm_app_poll`
  and `bm_app_read_meters`; `main.c` calls them only with `--no-server`.
- **Commands run on the server thread.** `engine.start`, `session.open` (with
  its recovery pass) and the end of a recording therefore hold up every page
  for as long as they take. ARCHITECTURE 13 plans to move the finalising off
  this thread (h).
- **`bm_app_get_status` resets the load peak** for whoever asks. The server
  keeps the highest value between two `status` messages itself, but
  `breadmixd --verbose`, and `--duration` with a real backend (every 10 ms),
  also ask and so hide peaks from the page.
- **`state` and lost events.** `bm_app` sends one `BM_APP_EVT_STATE` in place
  of events it lost, with the old revision. The server compares the text of
  the last `state`, not the revision, before it leaves one out.
- **`Takes` and `notice` events** that are lost the same way are not made
  good: nothing tells the server that they were among them.
- **`session_name_from_dir`** (`app.c`) cuts a long directory name at 47
  bytes, possibly inside a character; the JSON writer then puts U+FFFD there.
- **A named pipe under the web root** would block the server thread when
  asked for: `bm_fs_info` does not tell a regular file from others.
- **Saved "without being asked"** (PROTOCOL 5.6: at take start and stop, on
  close, on exit) is marked (h) in ARCHITECTURE 13 and is not there yet: only
  `session.new` and `session.save` write the file.
