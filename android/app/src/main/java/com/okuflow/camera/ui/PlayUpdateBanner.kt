package com.okuflow.camera.ui

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.border
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.LiveRegionMode
import androidx.compose.ui.semantics.heading
import androidx.compose.ui.semantics.liveRegion
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.tooling.preview.Preview
import androidx.compose.ui.unit.dp
import com.okuflow.camera.R
import com.okuflow.camera.ui.theme.OkuFlowCameraTheme

/** Shown only while Google Play reports a pending update and the phone is online. */
@Composable
fun PlayUpdateBanner(onUpdate: () -> Unit) {
    val shape = RoundedCornerShape(12.dp)
    Column(
        Modifier.fillMaxWidth().padding(horizontal = 20.dp, vertical = 4.dp)
            .border(BorderStroke(2.dp, Color.White), shape).padding(16.dp)
            .semantics { liveRegion = LiveRegionMode.Polite },
        verticalArrangement = Arrangement.spacedBy(8.dp),
    ) {
        Text(stringResource(R.string.play_update_title), style = MaterialTheme.typography.titleLarge,
            color = MaterialTheme.colorScheme.onBackground, modifier = Modifier.semantics { heading() })
        Text(stringResource(R.string.play_update_body), style = MaterialTheme.typography.bodyLarge,
            color = MaterialTheme.colorScheme.onBackground)
        OutlinedButton(onClick = onUpdate, shape = shape, border = BorderStroke(2.dp, Color.White),
            modifier = Modifier.fillMaxWidth().heightIn(min = 56.dp)) {
            Text(stringResource(R.string.play_update_action), textAlign = TextAlign.Center)
        }
    }
}

@Preview(name = "Play update", widthDp = 360)
@Composable
private fun PlayUpdateBannerPreview() {
    OkuFlowCameraTheme { PlayUpdateBanner(onUpdate = {}) }
}
