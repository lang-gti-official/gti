Reject a class whose destructor reads views it keeps in a vector, or in other
storage reached through a pointer, when the viewed text is declared after the
object and so is destroyed first. Previously the destructor read freed text.
