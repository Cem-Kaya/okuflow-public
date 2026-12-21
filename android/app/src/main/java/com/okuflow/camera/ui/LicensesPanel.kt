package com.okuflow.camera.ui

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.safeDrawingPadding
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.text.selection.SelectionContainer
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.heading
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.okuflow.camera.R
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext

/**
 * Original upstream license/NOTICE texts are read only when this screen is
 * opened. They run to about two megabytes with Google's license texts, so
 * paragraphs are laid out lazily as they scroll into view.
 */
@Composable
fun LicensesPanel(onBack: () -> Unit) {
    val context = LocalContext.current
    var paragraphs by remember { mutableStateOf<List<String>?>(null) }
    var failed by remember { mutableStateOf(false) }
    LaunchedEffect(context) {
        val result = withContext(Dispatchers.IO) {
            runCatching {
                context.assets.open("licenses/OPEN_SOURCE_NOTICES.txt").bufferedReader().use { it.readText() }
                    .split("\n\n").filter { it.isNotBlank() }
            }
        }
        paragraphs = result.getOrNull()
        failed = result.isFailure
    }
    Surface(Modifier.fillMaxSize(), color = MaterialTheme.colorScheme.background,
        contentColor = MaterialTheme.colorScheme.onBackground) {
        LazyColumn(Modifier.fillMaxSize().safeDrawingPadding(), contentPadding = PaddingValues(20.dp),
            verticalArrangement = Arrangement.spacedBy(20.dp)) {
            item {
                OutlinedButton(onClick = onBack, modifier = Modifier.fillMaxWidth().heightIn(min = 56.dp)) {
                    Text(stringResource(R.string.action_back_settings))
                }
            }
            item {
                Text(stringResource(R.string.licenses_title), fontSize = 28.sp, lineHeight = 36.sp,
                    modifier = Modifier.semantics { heading() })
            }
            val loaded = paragraphs
            if (loaded == null) item {
                Text(stringResource(if (failed) R.string.licenses_unavailable else R.string.licenses_loading),
                    fontSize = 18.sp, lineHeight = 26.sp)
            } else items(loaded) { paragraph ->
                SelectionContainer { Text(paragraph, fontSize = 18.sp, lineHeight = 26.sp) }
            }
        }
    }
}
