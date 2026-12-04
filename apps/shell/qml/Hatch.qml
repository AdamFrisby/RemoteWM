import QtQuick

// Diagonal stripe pattern: the non-colour cue for "not live" and "protected" surfaces (§12.6).
Item {
    id: hatch
    property color stripe: "#FFFFFF"
    property real stripeOpacity: 0.08
    property int spacing: 16
    property int thickness: 5
    clip: true
    Repeater {
        model: Math.max(0, Math.min(400, Math.ceil((hatch.width + hatch.height) / hatch.spacing) + 1))
        Rectangle {
            required property int index
            // Each stripe is long enough to cross the whole item at 45 degrees and is centred vertically.
            x: index * hatch.spacing - hatch.height / 2
            y: (hatch.height - height) / 2
            width: hatch.thickness
            height: hatch.height * 1.4143 + hatch.thickness * 2
            rotation: 45
            transformOrigin: Item.Center
            color: hatch.stripe
            opacity: hatch.stripeOpacity
            antialiasing: true
        }
    }
}
