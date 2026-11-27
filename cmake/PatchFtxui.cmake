# Version-locked local extension for FTXUI v6.1.9, commit
# 5cfed50702f52d51c1b189b5f97f8beaf5eaa2a6. Call after FetchContent_MakeAvailable.
# Both files are validated before either is written. Already-patched inputs are
# accepted only if they match this exact patch, not just a sentinel/comment.
include_guard(GLOBAL)

function(_nai_ftxui_replace var old new)
  string(FIND "${${var}}" "${old}" at)
  if(at EQUAL -1)
    message(FATAL_ERROR "nai-tui FTXUI frame hooks: missing pinned patch anchor")
  endif()
  string(REPLACE "${old}" "${new}" content "${${var}}")
  set(${var} "${content}" PARENT_SCOPE)
endfunction()

function(nai_enable_ftxui_frame_hooks ftxui_SOURCE_DIR)
  if(NOT IS_DIRECTORY "${ftxui_SOURCE_DIR}")
    message(FATAL_ERROR "nai-tui FTXUI frame hooks: missing FetchContent source directory")
  endif()
  set(header "${ftxui_SOURCE_DIR}/include/ftxui/component/screen_interactive.hpp")
  set(source "${ftxui_SOURCE_DIR}/src/ftxui/component/screen_interactive.cpp")
  set(header_upstream "b4f015ec9afbf615627532d958a2f2b0853d4d0382a1ccdba5a9f8a52ae86371")
  set(source_upstream "346dff2f934a785ec6bd8fbeef453d0ef6598866a2d14dbd24102eebd1049b00")
  set(header_patched "94a4ea90763144430615b3bc5911fe2af82ce44f17ecaef96212aa9eed4037a3")
  set(source_patched "e3e3f74b4bffe22f283a22ed25e82c3ea60263a6702390b8902b1276358c1768")

  foreach(kind IN ITEMS header source)
    if(NOT EXISTS "${${kind}}")
      message(FATAL_ERROR "nai-tui FTXUI frame hooks: missing ${${kind}}")
    endif()
    file(SHA256 "${${kind}}" ${kind}_hash)
    if(NOT ${kind}_hash STREQUAL ${kind}_upstream AND NOT ${kind}_hash STREQUAL ${kind}_patched)
      message(FATAL_ERROR
        "nai-tui FTXUI frame hooks: ${${kind}} does not match pristine FTXUI v6.1.9 "
        "or the exact nai-tui patch (SHA-256 ${${kind}_hash}). Use a clean v6.1.9 checkout.")
    endif()
  endforeach()

  if(header_hash STREQUAL header_upstream)
    file(READ "${header}" h)
    _nai_ftxui_replace(h [=[  void TrackMouse(bool enable = true);
]=] [=[  void TrackMouse(bool enable = true);

  // Synchronous terminal output hooks on the loop thread. Set before Loop().
  // before_draw runs before each real frame and before terminal cleanup;
  // after_draw runs after the frame and its cursor placement are flushed.
  // Empty callbacks are disabled. Callbacks must not throw or re-enter the
  // loop and must leave cursor position and terminal attributes unchanged.
  void SetFrameHooks(Closure before_draw, Closure after_draw);
]=])
    _nai_ftxui_replace(h [=[  void Uninstall();
]=] [=[  void Uninstall(bool frame_cleanup_done = false);
  void RunFrameHook(const Closure& hook);
]=])
    _nai_ftxui_replace(h [=[  bool frame_valid_ = false;
]=] [=[  bool frame_valid_ = false;
  Closure before_draw_;
  Closure after_draw_;
]=])
    string(SHA256 new_header_hash "${h}")
  endif()

  if(source_hash STREQUAL source_upstream)
    file(READ "${source}" cc)
    _nai_ftxui_replace(cc [=[// private
void ScreenInteractive::PreMain() {]=] [=[void ScreenInteractive::SetFrameHooks(Closure before_draw, Closure after_draw) {
  before_draw_ = std::move(before_draw);
  after_draw_ = std::move(after_draw);
}

// private
void ScreenInteractive::RunFrameHook(const Closure& hook) {
  if (hook) {
    std::cout.flush();
    hook();
    std::cout.flush();
  }
}

// private
void ScreenInteractive::PreMain() {]=])
    _nai_ftxui_replace(cc [=[    std::swap(suspended_screen_, g_active_screen);
    // Reset cursor position to the top of the screen and clear the screen.]=] [=[    std::swap(suspended_screen_, g_active_screen);
    suspended_screen_->RunFrameHook(suspended_screen_->before_draw_);
    // Reset cursor position to the top of the screen and clear the screen.]=])
    _nai_ftxui_replace(cc [=[    suspended_screen_->Uninstall();]=] [=[    suspended_screen_->Uninstall(/*frame_cleanup_done=*/true);]=])
    _nai_ftxui_replace(cc [=[void ScreenInteractive::PostMain() {
  // Put cursor position at the end of the drawing.]=] [=[void ScreenInteractive::PostMain() {
  RunFrameHook(before_draw_);
  // Put cursor position at the end of the drawing.]=])
    _nai_ftxui_replace(cc [=[    Uninstall();
    std::swap(g_active_screen, suspended_screen_);]=] [=[    Uninstall(/*frame_cleanup_done=*/true);
    std::swap(g_active_screen, suspended_screen_);]=])
    _nai_ftxui_replace(cc [=[  } else {
    Uninstall();

    std::cout << '\r';]=] [=[  } else {
    Uninstall(/*frame_cleanup_done=*/true);

    std::cout << '\r';]=])
    _nai_ftxui_replace(cc [=[void ScreenInteractive::Uninstall() {
  ExitNow();]=] [=[void ScreenInteractive::Uninstall(bool frame_cleanup_done) {
  if (!frame_cleanup_done) {
    RunFrameHook(before_draw_);
  }
  ExitNow();]=])
    _nai_ftxui_replace(cc [=[  const bool resized = (dimx != dimx_) || (dimy != dimy_);
  ResetCursorPosition();]=] [=[  const bool resized = (dimx != dimx_) || (dimy != dimy_);
  RunFrameHook(before_draw_);
  ResetCursorPosition();]=])
    _nai_ftxui_replace(cc [=[  std::cout << ToString() << set_cursor_position;
  Flush();
  Clear();]=] [=[  std::cout << ToString() << set_cursor_position;
  Flush();
  RunFrameHook(after_draw_);
  Clear();]=])
    _nai_ftxui_replace(cc [=[  if (signal == SIGTSTP) {
    Post([&] {
      ResetCursorPosition();
      std::cout << ResetPosition(/*clear*/ true);  // Cursor to the beginning
      Uninstall();]=] [=[  if (signal == SIGTSTP) {
    Post([&] {
      RunFrameHook(before_draw_);
      ResetCursorPosition();
      std::cout << ResetPosition(/*clear*/ true);  // Cursor to the beginning
      Uninstall(/*frame_cleanup_done=*/true);]=])
    string(SHA256 new_source_hash "${cc}")
  endif()

  if((DEFINED new_header_hash AND NOT new_header_hash STREQUAL header_patched) OR
     (DEFINED new_source_hash AND NOT new_source_hash STREQUAL source_patched))
    message(FATAL_ERROR "nai-tui FTXUI frame hooks: patch output hash mismatch; no inputs changed")
  endif()

  if(DEFINED new_header_hash)
    file(WRITE "${header}.nai-frame-hooks.tmp" "${h}")
    file(RENAME "${header}.nai-frame-hooks.tmp" "${header}")
  endif()
  if(DEFINED new_source_hash)
    file(WRITE "${source}.nai-frame-hooks.tmp" "${cc}")
    file(RENAME "${source}.nai-frame-hooks.tmp" "${source}")
  endif()
endfunction()
