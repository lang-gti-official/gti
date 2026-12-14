Lambdas can directly return another lambda that owns its captures, including move-only values. Borrowing captures still cannot escape through return inference.
