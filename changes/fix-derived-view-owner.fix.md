Reject text views that outlive their owner when they are stored in an object
whose class has a base class with a generated default constructor. Such
views could be saved in a global after the string was gone (GTI-S2045 is
now reported, as for a class without a base), and some valid reads through
the base class are no longer refused.
