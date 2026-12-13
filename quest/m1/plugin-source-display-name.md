# [XS] Show the OBS source as "MoQ Source"

## Goal

OBS's Add Source menu lists the plugin's source as **MoQ Source**, matching the root `README.md` and the [OBS plugin docs](https://doc.moq.dev/bin/obs), instead of today's "Moq Source (MoQ)" from `plugin/src/moq-source.cpp`.

## Plan

Change only the display name returned by the source's `get_name` callback, keeping the source id unchanged so existing scene collections still load it. Found in https://github.com/moq-dev/obs/pull/78.

Public API: none. Wire: none.
