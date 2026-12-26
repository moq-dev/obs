# Dependency trims and packaging hygiene

## Goal

Trim unused, duplicated, and bloated dependencies across `plugin/`, `ingest/` Docker/AWS packaging, and JS/Bun workspaces to reduce build times, container/closure sizes, and cross-platform drift without adding new dependencies or changing wire formats.

## Plan

