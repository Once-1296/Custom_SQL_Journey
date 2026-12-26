# JavaScript analytics

Web analytics on one table of page views. Events arrive in time order and are ingested in
batches of 5,000 per transaction; dashboards ask for the busiest pages in the last hour, traffic
by country, and the slowest pages.

```bash
MAPSQL_NODE=$MAPSQL/node node analytics.js [EVENTS ...]     # default 100000 1000000
```

It compares MapSQL's row layout, MapSQL's column layout with a zone map on the time column
(`CREATE INDEX views_ts ON views USING zonemap (ts)`), and Node's built-in `node:sqlite` with a
B-tree index on the time. A zone map keeps each row group's smallest and largest time, so a time
window skips the row groups outside it: the more events, the more it skips.

The numbers for 100,000 and 1,000,000 events are in [RESULTS.md](RESULTS.md).
