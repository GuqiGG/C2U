# Agent notes

Start with `docs/HANDOFF.md` (Chinese): project goals and decisions the user already made,
current progress, how to build/test/run, next steps, and known pitfalls.
Then `README.md` and `ue-plugin/README.md`. Reply to the user in Chinese.

- Check rendered changes by looking at `target/ue-snapshots/*.png` after
  `ue-plugin/tests/run_ue_tests.ps1`, not only at test results.
- Ask before committing and never push: the remote is `origin` =
  https://github.com/GuqiGG/C2U (public) and the user pushes it themselves.
  `renderer 5.8/` is git-ignored and stays out.
- `site/` is the project's static web page (plain HTML/CSS, images in `site/assets`).
