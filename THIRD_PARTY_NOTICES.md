# Third-party dependencies

The newly authored pg_ngt code is licensed under the MIT License in `LICENSE`.
This does not replace any third-party license, including NGT's Apache 2.0 terms.

## NGT

- Source: https://github.com/NGT-labs/NGT
- Version: v2.9.2
- Commit: `210448b8c6384b68ce971bce004b3084a23ef4e0`
- License: Apache License 2.0; full text is preserved in `vendor/NGT/LICENSE`.
- Copyright notices include Yahoo Japan Corporation, SAKURA internet Inc., and
  Masajiro Iwasaki; retain the applicable original file-level notices in sources.
- NGT is built from an unmodified upstream checkout and statically linked.
- Upstream README patent non-assertion statement:

  > The holders of patents covering technologies used in this software will not
  > assert those patent rights against users of this software, provided that the
  > software is used in compliance with the Apache License, Version 2.0.

Binary installs include the upstream license and README, renamed to
`NGT-LICENSE.txt` and `NGT-README.md`. Source distributions that bundle NGT must
retain the upstream license and applicable source notices. Offline source
distributions must actually include the pinned NGT source; a URL alone is not
an offline source bundle. No upstream NOTICE file was found in this checkout.

## pgvector

- Source: https://github.com/pgvector/pgvector
- Development dependency: v0.8.7, commit
  `f37c13f68b57d2c3472b2214fbcff699d6d34876`.
- License: PostgreSQL License.
- Used as an installed dependency providing `vector`, `<->`, `l2_distance`,
  and the public `vector.h` header. No ANN or storage implementation is copied
  or ported into pg_ngt. The development checkout is only built as a dependency.

## Python client dependencies

The separate `pg-ngt` Python distribution (import name `pgngt`) depends on the
installed `pgvector` Python package, using only its public Psycopg registration
functions and vector types. It does not copy its adapters or ANN implementations.
The optional `psycopg` extra installs Psycopg 3 and its binary driver. Dependencies
retain their own licenses and notices, supplied in their respective distributions.
The client wheel itself contains only newly authored Python helpers and the MIT
license, not PostgreSQL/NGT binaries or native sources. Tests used pgvector-python
0.5.1 and Psycopg 3.3.9; these are distinct from the server pgvector version above.

## Node.js client dependencies

The separate `pg-ngt` npm distribution uses the public `pgvector` (pgvector-node)
`registerTypes` and `toSql` functions and the `pg` (node-postgres) driver. It does
not copy their adapters or implement ANN in JavaScript. These packages and the
`@types/pg` declaration dependency retain their own licenses/notices as supplied
by npm. The local tarball includes only newly authored JavaScript, declarations,
documentation and MIT license, not third-party source trees/native binaries.
Tests used pgvector-node 0.3.1, node-postgres 8.23.1 and TypeScript 5.9.3.

## Go client dependencies

The unpublished local Go module (`example.com/pgngt`, package `pgngt`) uses pgx v5,
pgvector-go and its public pgx adapter. Vector codecs and ANN implementations are
not copied. The Go source archive contains newly authored client code/tests/docs,
the MIT license and module dependency checksums, not third-party source trees or
server binaries. Dependencies retain their original licenses in their respective
modules. Selected versions are pgx v5.13.0 and pgvector-go/pgx adapter v0.4.1.

## PostgreSQL public helper headers

The candidate-ID set instantiates PostgreSQL's installed `lib/simplehash.h` and
uses its public hash utilities. These are PostgreSQL headers, not pgvector ANN
code. Applicable notices from the template:

Portions Copyright (c) 1996-2025, PostgreSQL Global Development Group

Portions Copyright (c) 1994, Regents of the University of California

The PostgreSQL License permission and disclaimer text is reproduced below and
applies to these helper headers as well as the pgvector public header dependency.

The license notice for the public header dependency is preserved below:

Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group

Portions Copyright (c) 1994, The Regents of the University of California

Permission to use, copy, modify, and distribute this software and its
documentation for any purpose, without fee, and without a written agreement
is hereby granted, provided that the above copyright notice and this
paragraph and the following two paragraphs appear in all copies.

IN NO EVENT SHALL THE UNIVERSITY OF CALIFORNIA BE LIABLE TO ANY PARTY FOR
DIRECT, INDIRECT, SPECIAL, INCIDENTAL, OR CONSEQUENTIAL DAMAGES, INCLUDING
LOST PROFITS, ARISING OUT OF THE USE OF THIS SOFTWARE AND ITS
DOCUMENTATION, EVEN IF THE UNIVERSITY OF CALIFORNIA HAS BEEN ADVISED OF THE
POSSIBILITY OF SUCH DAMAGE.

THE UNIVERSITY OF CALIFORNIA SPECIFICALLY DISCLAIMS ANY WARRANTIES,
INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY
AND FITNESS FOR A PARTICULAR PURPOSE.  THE SOFTWARE PROVIDED HEREUNDER IS
ON AN "AS IS" BASIS, AND THE UNIVERSITY OF CALIFORNIA HAS NO OBLIGATIONS TO
PROVIDE MAINTENANCE, SUPPORT, UPDATES, ENHANCEMENTS, OR MODIFICATIONS.
