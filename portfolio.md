---
title: LuxCore
line: A search library you can embed, with BM25 ranking and typo tolerance
language: C++20
status: finished
featured: true
keywords: [search, library, lucene, bm25, index, memory, fuzzy, typo, cpp, c++, engine]
source: https://github.com/Flame338/LuxCore
numbers:
  - value: 1.1 ms
    caption: or less for 99% of keystrokes on 100,000 documents. It was 2.0 ms.
  - value: 3.4×
    caption: less RAM for an index of 30,662 files, from 387 MB to 114 MB. The saved index file is byte-for-byte the same.
  - value: 733 KB
    caption: for the compiled library, with no dependencies beyond the C++ standard library.
summary: A full-text search library you can embed, modeled on Apache Lucene. It has an inverted index, BM25 ranking, search-as-you-type that forgives typos, and a query parser with booleans and phrases.
---

## What it is

LuxCore indexes small local collections in RAM: notes, app content, file names. As you type, it completes the last word, tolerates a typo, and highlights the words that matched. The index saves to one binary file, and loading checks every length in that file before allocating memory for it.

Other languages reach it through a C API. There is a Python example in the repo.

## The hard part

The slowest keystrokes were the shortest ones. A prefix of two or three letters can match many words. To answer it, the search was allocating and merging tens of thousands of postings, the records of which documents contain a word.

I changed it to merge the sorted postings pairwise and to pick the top results without sorting everything. That took the p99 keystroke time from 2.0 ms to 1.1 ms. In the table, p50 is the median keystroke, and 95% and 99% of keystrokes finish within the p95 and p99 times.

![Paired bars, before and after. Keystroke latency on 100,000 documents: p50 143 µs to 115 µs, p95 1,163 µs to 742 µs, p99 2,019 µs to 1,111 µs. Index memory for 30,662 files: 387 MB to 114 MB, 3.4 times less.](docs/portfolio/latency.svg)

bench/RESULTS.md · 100,000 documents

|     | before   | after    |
| --- | -------- | -------- |
| p50 | 143 µs   | 115 µs   |
| p95 | 1,163 µs | 742 µs   |
| p99 | 2,019 µs | 1,111 µs |

I re-ran the same benchmark on 19 November against the final code, alternating it with the build from that change, 7 runs each on the same machine. The machine measured slower that day, so compare these two columns with each other rather than with the table above. The later changes include a small cache of possible typo corrections, one per thread, so the search does not look up a finished word again on every keystroke.

Re-run on 19 Nov 2026 · median of 7 alternating runs · identical results, 0 errors

|     | after that change | final    |
| --- | ----------------- | -------- |
| p50 | 152 µs            | 23 µs    |
| p95 | 908 µs            | 254 µs   |
| p99 | 1,335 µs          | 996 µs   |

## Where I left it

LuxCore is finished. It does what I set out to build, and I'm not adding to it.

One limit stays. Searching while another thread indexes is slower than searching alone. With one writer adding a document every 200 microseconds, eight reader threads drop from 33,161 keystrokes a second to 14,431. A cheaper lock made no difference, because a queued write blocks the reads behind it.
