# Publish Checklist

Use this checklist before publishing the repository.

## Content

- The root README explains the project purpose and boundary.
- Each component has its own README.
- `docs/` contains architecture, build, test, performance, licensing, and publish notes.
- `manifests/` contains machine-readable component and test metadata.

## Safety

- Remove private hostnames, socket paths, and temporary debug output.
- Replace local absolute paths with environment variables or relative links.
- If sample logs are published, scrub them first.

## Code

- Patch series should have proper authorship, dates, and sign-off lines.
- Source mirrors should keep the upstream license headers intact.
- Experimental branches should stay clearly separated from the baseline narrative.

## After publishing

- The landing page should make the repository purpose obvious.
- Component entry points should be easy to find.
- The test matrix should point readers to reproducible smoke tests.
