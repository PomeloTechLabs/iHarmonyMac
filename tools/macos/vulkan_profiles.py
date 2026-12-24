"""Validate both OHOS Vulkan routes before staging and in the packaged ELF."""

CEILING = b"test ceiling=Vulkan1.2"
SYNC = (b"vkCmdPipelineBarrier2", b"vkQueueSubmit2", b"vkCmdWriteTimestamp2")


def check_renderer(data, *, allow_ceiling=False):
    # Require exact command names. A KHR name alone contains its core name.
    required = [b"extensions12", b"core13"]
    required.extend(cmd + suffix + b"\0" for cmd in SYNC for suffix in (b"", b"KHR"))
    missing = [name.rstrip(b"\0").decode() for name in required if name not in data]
    if missing:
        raise ValueError("Rebuild the automatic Vulkan 1.2/1.3 renderer with gpu/build-ohos.sh. "
                         "Missing " + ", ".join(missing))
    capped = CEILING in data
    if capped and not allow_ceiling:
        raise ValueError("The Vulkan 1.2 test library is for diagnostics only. "
                         "Build the default renderer for packaging.")
    return capped
