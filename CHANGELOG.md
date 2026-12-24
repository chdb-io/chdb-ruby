# chdb-ruby Changelog

## [Unreleased]

- The engine is chDB core v26.12.1-rc.1 (ClickHouse 26.12).
- Scalar user-defined functions: `Database#register_scalar_function` and
  `ChDB::ScalarFunction` call a Ruby block from SQL, per row or per batch, and
  `Database#drop_scalar_function` unregisters it. Functions are process-wide.
  Needs chDB core v26.11.2-rc.3 or later.
- Calls into chDB release the GVL, so other Ruby threads keep running during a
  query, and run on a helper thread with a large stack: queries from threads
  other than the main one no longer fail with `TOO_DEEP_RECURSION`.
- `ChDB.library_version` returns the version of the loaded libchdb.
- Windows x86_64 is supported, with RubyInstaller and its DevKit.
- `Database#close` closes the connection before it removes the directory of a
  `:memory:` database, not after.
- `Database#send_query` returns the header of a query without rows, and the
  totals and extremes. They come in a last chunk that has data but no rows.

## [0.2.0] - 2026-11-05

- The engine is chDB core v26.11.0-rc.2 (ClickHouse 26.11), downloaded from
  chdb-io/chdb-core's releases during `gem install`; 0.1.0 used chdb 3.1.2.
- Streaming queries: results can be read chunk by chunk instead of all at once.
- Query, streaming, connection and library-loading errors are raised as
  `ChDB::Exception`, a `StandardError`, so `rescue => e` and `rescue ChDB::Exception`
  catch them; they were plain `::Exception` before.
