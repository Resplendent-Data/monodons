# Contributing to Monodons

Start with the [build instructions](README.md) and [source map](AGENTS.md). Use the pinned compiler and a separate environment. Keep changes focused. For a bug, include a minimal synthetic reproduction, expected result, actual result, engine versions and platform. Preserve the original failure when a retry succeeds.

Run the quick test and the full differential suite before proposing a change. Test the installed wheel when changing packaging and build the Blood example when changing native interfaces. Explain changes to any accepted differences. For performance work include the commands, data generator, all trial results and failures. Verify correctness before comparing speed.

Submit only work you have permission to contribute under Apache 2.0. Identify adapted material, upstream version, license and notices. Describe significant AI assistance and how you checked the result. Never include confidential inputs, real credentials, private logs or local database files.

Maintainers review compatibility, correctness, data handling, licensing and test evidence. They decide which changes to merge and when to release. Discuss changes to the file format or public interfaces before implementing them. Follow the [security instructions](SECURITY.md) for sensitive reports and the [code of conduct](CODE_OF_CONDUCT.md) everywhere.
