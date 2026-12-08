#pragma once
#include <QRect>
#include <QString>

// The desk's taskbar on a session's output, for a client that asks for it (taskbar=true, or a
// TASKBAR message): a Plasma panel made there through plasmashell's scripting interface, with
// Plasma's default panel's widgets, and removed again when it is no longer wanted. The agent's
// outputs otherwise get no panel, as the desk layout keeps the desk's own off them.
//
// Each panel the agent makes is marked in its own configuration, so one left by an agent that did
// not end cleanly is found and removed when the next one starts (removeLeftovers).

namespace remora::hostagent {

class PlasmaPanel {
public:
    ~PlasmaPanel();

    // A panel on the screen at `geometry` (logical, as the desk lays it out), or the one already
    // made moved there, when the output was replaced (a reflow). False with *error when
    // plasmashell is not answering or no screen is at that geometry.
    bool showOn(QRect geometry, QString *error);
    void remove();
    bool shown() const { return id_ >= 0; }
    QRect geometry() const { return geometry_; }

    // Removes every panel an agent made: at the agent's start, when none of its own exists.
    static void removeLeftovers();

private:
    int id_ = -1;  // the panel's containment id in plasmashell
    QRect geometry_;
};

}  // namespace remora::hostagent
