#pragma once

// One started operation, as an io_context's loop sees it. The context
// (blake3pp/async_context.hpp) keeps a list of these; the operations in
// detail/async/ derive from it.
//
// Internal to the library.

namespace blake3pp::async::detail {

/// One started operation, as the context's loop sees it: something to
/// offer a round to, that eventually says it is finished.
///
/// Every member runs on the context's thread, inside the loop.
struct pipeline_node {
  pipeline_node* next = nullptr;
  /// Starts whatever this operation can start before the next flush.
  virtual void round() noexcept = 0;
  /// Whether this operation has nothing left to do.
  [[nodiscard]] virtual bool finished() const noexcept = 0;
  /// Windows this operation still has in flight, which is what tells
  /// the loop whether sleeping could ever be woken.
  [[nodiscard]] virtual unsigned outstanding() const noexcept = 0;
  /// Completes the receiver. Called once, after the node has been
  /// unlinked, and may destroy this object.
  virtual void report() noexcept = 0;
  /// Asks this operation to stop; the effect arrives in a later round.
  virtual void request_stop() noexcept = 0;

 protected:
  ~pipeline_node() = default;
};

}  // namespace blake3pp::async::detail
