Class and enum generic defaults are checked against their constraints again,
  even when nothing uses the default. The editor no longer rejects a valid
  default whose class satisfies the constraint through its own operators.
