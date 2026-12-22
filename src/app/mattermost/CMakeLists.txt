# msga_app_mattermost — the Mattermost workspace: one team of a server over
# its REST API v4 and WebSocket. Built only with -DMSGA_MULTIBACKEND=ON.
add_library(msga_app_mattermost STATIC
    api.cpp
    convert.cpp
    render.cpp
    backend.cpp
    session.cpp
    status_poll.cpp
)
# Posts are Markdown: this module's renderer (render.cpp) turns them into
# mrkdwn; the composer's converter lives in msga_app_core.
target_link_libraries(msga_app_mattermost PUBLIC msga_app_core msga_net msga_flags)
