#!/usr/bin/env python3
"""A social network's tables, made from Super User's (superuser.py's) users, posts and comments.

    tools/perf/realdata/social.py WORK [--copies N]

reads WORK/superuser/{users,posts,comments}.tsv and writes WORK/social/<table>.tsv (PostgreSQL's
COPY text format), WORK/social/schema.sql and WORK/social/indexes.sql, which run.py loads into
every engine as the `social` dataset (Part 9.6 of v3).

With --copies N (Part 10), N copies of Super User's users, posts and comments (ids N * 10^8 apart)
make one network N times the size in WORK/socialN (the dataset socialN): the follows and likes are
drawn from every copy's users, so the graph is one, not N. --copies 1 is the dataset above.

The real parts: the users, their posts (a question's title or the first 200 characters of an
answer, as the text of a post), the comments under them (a post's thread), the posts' tags. The
made parts, from a fixed seed:

- follows: every user who wrote something or has 10 reputation follows a number of others drawn
  from a log-normal distribution (median 12, a long tail up to 5,000), each chosen with a
  probability that grows with reputation (as reputation^0.9): most users are followed by a few,
  a few by hundreds of thousands, as on real social networks;
- likes: a post with a score of n has min(n, 500) likes from active users, the week after it;
- notifications: for a comment on someone's post, a third of the likes and a fifth of the
  follows, read if older than March 2024.

Counters (a user's followers, following and posts; a post's likes and replies) match the rows.
The data ends in the first week of April 2024, as the dump does; run.py's writes add rows dated
2024-04-08 and later, which its clean-up removes.
"""

import bisect
import itertools
import math
import random
import re
import sys
from pathlib import Path

SEED = 20261230
ESCAPES = str.maketrans({"\\": "\\\\", "\t": "\\t", "\n": "\\n", "\r": "\\r"})
END = "2024-04-07T23:59:59.000"

SCHEMA = """CREATE TABLE users (id BIGINT PRIMARY KEY, name TEXT, created TEXT, reputation BIGINT,
  followers BIGINT, following BIGINT, posts BIGINT);
CREATE TABLE posts (id BIGINT PRIMARY KEY, author_id BIGINT, created TEXT, body TEXT,
  likes BIGINT, replies BIGINT);
CREATE TABLE comments (id BIGINT PRIMARY KEY, post_id BIGINT, author_id BIGINT, created TEXT,
  body TEXT);
CREATE TABLE follows (follower_id BIGINT, followee_id BIGINT, created TEXT,
  PRIMARY KEY (follower_id, followee_id));
CREATE TABLE likes (user_id BIGINT, post_id BIGINT, created TEXT, PRIMARY KEY (user_id, post_id));
CREATE TABLE post_tags (post_id BIGINT, tag TEXT, created TEXT);
CREATE TABLE notifications (id BIGINT PRIMARY KEY, user_id BIGINT, kind TEXT, actor_id BIGINT,
  post_id BIGINT, created TEXT, seen BIGINT);
"""

# The lookups a social app makes: a user's posts by time, a post's thread and likes, who follows
# a user, a tag's latest posts, a user's notifications by time.
INDEXES = [("posts", ["author_id", "created"]), ("comments", ["post_id", "created"]),
           ("follows", ["followee_id"]), ("likes", ["post_id"]), ("post_tags", ["tag", "created"]),
           ("post_tags", ["created"]), ("notifications", ["user_id", "created"])]


def rows(path):
    with open(path, encoding="utf-8") as f:
        for line in f:
            yield line.rstrip("\n").split("\t")


def unescape(field):
    if field == "\\N":
        return None
    return (field.replace("\\t", "\t").replace("\\n", "\n").replace("\\r", "\r")
            .replace("\\\\", "\\"))


def tsv(value):
    if value is None:
        return "\\N"
    return str(value).translate(ESCAPES)


def text_of(html, limit):
    words = re.sub(r"\s+", " ", re.sub(r"<[^>]+>", " ", html or "")).strip()
    return words[:limit]


def later(rng, start, days):
    """An ISO time up to `days` after `start` (text), at most END."""
    stamp = start[:19]
    year, month, day = int(stamp[0:4]), int(stamp[5:7]), int(stamp[8:10])
    seconds = rng.randrange(int(days * 86400))
    day += seconds // 86400
    seconds %= 86400
    # Days roll over by 28 at most per month: close enough for made-up times, and still ordered.
    while day > 28:
        day -= 28
        month += 1
        if month > 12:
            month, year = 1, year + 1
    out = (f"{year:04d}-{month:02d}-{day:02d}T{seconds // 3600:02d}:{seconds // 60 % 60:02d}:"
           f"{seconds % 60:02d}.000")
    return min(out, END)


# How far apart the copies' ids are (--copies): above every id of Super User's, below the ids
# run.py's writes give new rows (2 * 10^9 and up).
COPY_IDS = 100_000_000


def main(work, copies=1):
    source = work / "superuser"
    out = work / ("social" if copies == 1 else f"social{copies}")
    out.mkdir(exist_ok=True)
    rng = random.Random(SEED)

    users = {}  # id: [name, created, reputation]
    for f in rows(source / "users.tsv"):
        if f[0] == "-1":
            continue  # the Community bot
        users[int(f[0])] = [unescape(f[3]) or "", unescape(f[2]) or END, int(f[1])]
    posts = {}  # id: [author, created, body, tags]
    for f in rows(source / "posts.tsv"):
        author = None if f[8] == "\\N" else int(f[8])
        if author not in users or f[1] not in ("1", "2"):
            continue
        body = unescape(f[12]) if f[1] == "1" else text_of(unescape(f[7]), 200)
        tags = re.findall(r"[^|<>]+", unescape(f[13]) or "")
        posts[int(f[0])] = [author, unescape(f[4]), (body or "")[:280], tags]
    comments = []  # (id, post, author, created, body)
    for f in rows(source / "comments.tsv"):
        post = int(f[1])
        author = None if f[5] == "\\N" else int(f[5])
        if post in posts and author in users:
            comments.append((int(f[0]), post, author, unescape(f[4]), text_of(unescape(f[3]), 200)))
    for k in range(1, copies):
        shift = k * COPY_IDS
        for u, (name, created, reputation) in list(users.items()):
            if u < COPY_IDS:
                users[u + shift] = [f"{name} ({k + 1})", created, reputation]
        for p, (author, created, body, tags) in list(posts.items()):
            if p < COPY_IDS:
                posts[p + shift] = [author + shift, created, body, tags]
        comments += [(c + shift, post + shift, author + shift, created, body)
                     for c, post, author, created, body in comments if c < COPY_IDS]
    print(f"{len(users)} users, {len(posts)} posts, {len(comments)} comments", flush=True)

    # Who follows whom.
    authors = sorted({p[0] for p in posts.values()})
    weights = list(itertools.accumulate((users[a][2] + 1) ** 0.9 for a in authors))
    active = sorted({p[0] for p in posts.values()} | {c[2] for c in comments} |
                    {u for u, v in users.items() if v[2] >= 10})
    follows = {}
    for follower in active:
        count = min(5000, int(rng.lognormvariate(math.log(12), 1.1)))
        chosen = set()
        for _ in range(count * 2):
            if len(chosen) >= count:
                break
            followee = authors[bisect.bisect(weights, rng.random() * weights[-1])]
            if followee != follower:
                chosen.add(followee)
        for followee in chosen:
            start = max(users[follower][1], users[followee][1])
            follows[(follower, followee)] = later(rng, start, 400)
    print(f"{len(follows)} follows", flush=True)

    # Likes, from a post's score.
    scores = {}
    for f in rows(source / "posts.tsv"):
        if int(f[0]) in posts:
            scores[int(f[0])] = int(f[5])
    likes = {}
    for post, (author, created, _, _) in posts.items():
        for _ in range(min(max(scores.get(post % COPY_IDS, 0), 0), 500)):
            user = active[rng.randrange(len(active))]
            if user != author:
                likes.setdefault((user, post), later(rng, created, 7))
    print(f"{len(likes)} likes", flush=True)

    counts = {u: [0, 0, 0] for u in users}  # followers, following, posts
    for follower, followee in follows:
        counts[followee][0] += 1
        counts[follower][1] += 1
    for author, *_ in posts.values():
        counts[author][2] += 1
    post_likes = {}
    for _, post in likes:
        post_likes[post] = post_likes.get(post, 0) + 1
    replies = {}
    for _, post, *_ in comments:
        replies[post] = replies.get(post, 0) + 1

    with open(out / "users.tsv", "w", encoding="utf-8") as f:
        for u, (name, created, reputation) in sorted(users.items()):
            f.write("\t".join(map(tsv, [u, name, created, reputation, *counts[u]])) + "\n")
    with open(out / "posts.tsv", "w", encoding="utf-8") as f:
        for p, (author, created, body, _) in sorted(posts.items()):
            f.write("\t".join(map(tsv, [p, author, created, body, post_likes.get(p, 0),
                                         replies.get(p, 0)])) + "\n")
    with open(out / "comments.tsv", "w", encoding="utf-8") as f:
        for c in sorted(comments):
            f.write("\t".join(map(tsv, c)) + "\n")
    with open(out / "follows.tsv", "w", encoding="utf-8") as f:
        for (follower, followee), created in sorted(follows.items()):
            f.write(f"{follower}\t{followee}\t{created}\n")
    with open(out / "likes.tsv", "w", encoding="utf-8") as f:
        for (user, post), created in sorted(likes.items()):
            f.write(f"{user}\t{post}\t{created}\n")
    with open(out / "post_tags.tsv", "w", encoding="utf-8") as f:
        for p, (_, created, _, tags) in sorted(posts.items()):
            for tag in tags:
                f.write(f"{p}\t{tsv(tag)}\t{created}\n")

    notes = []
    for _, post, author, created, _ in comments:
        if posts[post][0] != author:
            notes.append((created, posts[post][0], "comment", author, post))
    for (user, post), created in likes.items():
        if rng.random() < 1 / 3:
            notes.append((created, posts[post][0], "like", user, post))
    for (follower, followee), created in follows.items():
        if rng.random() < 1 / 5:
            notes.append((created, followee, "follow", follower, None))
    notes.sort(key=lambda n: (n[0], n[1], n[3]))
    with open(out / "notifications.tsv", "w", encoding="utf-8") as f:
        for i, (created, user, kind, actor, post) in enumerate(notes, 1):
            seen = 1 if created < "2024-03-01" else 0
            f.write("\t".join(map(tsv, [i, user, kind, actor, post, created, seen])) + "\n")
    print(f"{len(notes)} notifications", flush=True)

    (out / "schema.sql").write_text(SCHEMA)
    (out / "indexes.sql").write_text("".join(
        f"CREATE INDEX {table}_by_{'_'.join(columns)} ON {table} ({', '.join(columns)});\n"
        for table, columns in INDEXES))


if __name__ == "__main__":
    if len(sys.argv) == 2:
        main(Path(sys.argv[1]))
    elif len(sys.argv) == 4 and sys.argv[2] == "--copies" and sys.argv[3].isdigit():
        main(Path(sys.argv[1]), int(sys.argv[3]))
    else:
        sys.exit(__doc__)
