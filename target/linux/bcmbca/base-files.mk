# SPDX-License-Identifier: GPL-2.0-only
# There is no upstream target feed for this vendor kernel. Only use
# architecture-specific userspace packages from the matching release.
define FeedSourcesAppend
( \
	$(foreach feed,base luci packages, \
		echo 'src/gz %d_$(feed) %U/packages/%A/$(feed)';) \
) > $(1)
endef
