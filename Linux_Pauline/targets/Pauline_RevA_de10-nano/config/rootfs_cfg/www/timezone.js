/*
 * timezone.js
 * Gestion du timezone et de l'horloge pour la page config.html
 */

var currentTimezone = null;
var timezoneMessageBuffer = '';
var clockUpdateInterval = null;
var timezoneResponseWaiting = false;
var serverTimeBuffer = '';
var serverTimeWaiting = false;
var lastServerTime = null; // Dernière heure reçue du serveur (Date object)
var lastServerTimeComponents = null; // Composants de l'heure du serveur {hours, minutes, seconds, day, month, year}
var lastServerTimeTimestamp = null; // Timestamp (ms) de quand on a reçu cette heure

// Mapping des codes timezone vers les noms d'affichage
function getTimezoneDisplayName(code) {
	var names = {
		'france': 'France (Europe/Paris)',
		'japan': 'Japan (Asia/Tokyo)',
		'usa_east': 'USA Eastern (America/New_York)',
		'usa_central': 'USA Central (America/Chicago)',
		'usa_mountain': 'USA Mountain (America/Denver)',
		'usa_pacific': 'USA Pacific (America/Los_Angeles)',
		'europe_west': 'Europe West (Europe/London)'
	};
	return names[code] || code;
}

// Appliquer le timezone sélectionné
function applyTimezone() {
	var timezoneSelect = document.getElementById('timezone-select');
	if (!timezoneSelect) return;
	
	var selectedTimezone = timezoneSelect.value;
	
	// Vérifier que la connexion WebSocket est établie
	if (typeof ws === 'undefined' || !ws || ws.readyState !== WebSocket.OPEN) {
		alert('WebSocket connection not established. Please wait for connection.');
		return;
	}
	
	// Vider le buffer AVANT d'envoyer la commande pour éviter la pollution
	timezoneMessageBuffer = '';
	timezoneResponseWaiting = true;
	
	// Afficher un message de confirmation
	var statusMsg = document.getElementById('current-timezone-display');
	if (statusMsg) {
		statusMsg.textContent = 'Applying ' + getTimezoneDisplayName(selectedTimezone) + '...';
		statusMsg.style.color = '#FF9800';
	}
	
	// Envoyer la commande timezone
	var command = 'timezone ' + selectedTimezone + '\n';
	ws.send(command);
	
	// Mettre un timeout de sécurité pour vérifier le résultat après 3 secondes
	// (mais le parser devrait mettre à jour l'affichage dès qu'il détecte la réponse)
	setTimeout(function() {
		if (timezoneResponseWaiting) {
			// Si on attend encore une réponse après 3 secondes, vérifier l'état actuel
			timezoneResponseWaiting = false;
			updateCurrentTimezone();
		}
	}, 3000);
}

function changeTimezone(timezone) {
	// Cette fonction est appelée lors du changement de sélection
	// On peut ajouter une validation ici si nécessaire
}

// Mettre à jour l'affichage du timezone actuel
function updateCurrentTimezone() {
	
	// Vérifier que la connexion WebSocket est établie
	if (typeof ws === 'undefined' || !ws || ws.readyState !== WebSocket.OPEN) {
		return;
	}
	
	// Envoyer la commande pour obtenir le timezone actuel
	// Ne pas marquer timezoneResponseWaiting = true pour "timezone current"
	// car on ne veut pas afficher d'erreur si la commande réussit
	// On va juste parser la réponse quand elle arrive
	timezoneMessageBuffer = '';
	
	ws.send('timezone current\n');
}

// Parser la réponse de la commande timezone
function parseTimezoneResponse(message) {
	
	// Toujours parser si on a un message, même si timezoneResponseWaiting est false
	// (pour gérer les cas où on reçoit des messages inattendus)
	if (!message) return false;
	
	// Ajouter le message au buffer
	if (message) {
		timezoneMessageBuffer += message;
	}
	
	var lines = timezoneMessageBuffer.split('\n');
	var timezoneFound = false;
	
	
	for (var i = 0; i < lines.length; i++) {
		var line = lines[i].trim();
		
		// Gérer le cas "No timezone configured" en premier
		if (line.indexOf('No timezone configured') !== -1) {
			currentTimezone = null;
			updateTimezoneDisplay();
			timezoneResponseWaiting = false;
			// Limiter le buffer aux 50 dernières lignes
			var bufferLines = timezoneMessageBuffer.split('\n');
			if (bufferLines.length > 50) {
				timezoneMessageBuffer = bufferLines.slice(-50).join('\n');
			}
			return false;
		}
		
		// Si on reçoit une erreur lors d'une lecture (timezoneResponseWaiting = false),
		// ne pas afficher l'erreur, juste ignorer et continuer
		// (cela peut arriver si le timezone actuel n'est pas valide)
		if (!timezoneResponseWaiting && 
		    (line.indexOf('ERROR') !== -1 || 
		     line.indexOf('Timezone command failed') !== -1 ||
		     (line.indexOf('Timezone file') !== -1 && line.indexOf('not found') !== -1))) {
			// Ignorer silencieusement - c'est juste une lecture qui a échoué
			// On ne met pas à jour l'affichage, on laisse tel quel
			// Ne pas traiter cette erreur, continuer le parsing
		}
		
		// Chercher "Current timezone:" ou "Timezone set to:"
		if (line.indexOf('Current timezone:') !== -1 || line.indexOf('Timezone set to:') !== -1) {
			
			// Extraire le nom du timezone
			var match = line.match(/(?:Current timezone:|Timezone set to:)\s*(.+)/);
			if (match && match[1]) {
				var tzString = match[1].trim();
				
				// Nettoyer le chemin si c'est un chemin complet (ex: /usr/share/zoneinfo/Europe/Paris -> Europe/Paris)
				if (tzString.indexOf('/usr/share/zoneinfo/') === 0) {
					tzString = tzString.substring('/usr/share/zoneinfo/'.length);
				} else if (tzString.indexOf('/zoneinfo/') !== -1) {
					tzString = tzString.substring(tzString.indexOf('/zoneinfo/') + '/zoneinfo/'.length);
				}
				
				// Extraire juste le nom du timezone si format "Europe/Paris (France)" ou "France (Europe/Paris)"
				var parenMatch = tzString.match(/^([^(]+)/);
				if (parenMatch) {
					tzString = parenMatch[1].trim();
				}
				
				
				// Mapper le timezone à notre code
				if (tzString.indexOf('Europe/Paris') !== -1 || tzString.indexOf('France') !== -1 || tzString.indexOf('france') !== -1) {
					currentTimezone = 'france';
					timezoneFound = true;
				} else if (tzString.indexOf('Asia/Tokyo') !== -1 || tzString.indexOf('Japan') !== -1 || tzString.indexOf('japan') !== -1) {
					currentTimezone = 'japan';
					timezoneFound = true;
				} else if (tzString.indexOf('America/New_York') !== -1 || tzString.indexOf('USA Eastern') !== -1 || tzString.indexOf('usa_east') !== -1) {
					currentTimezone = 'usa_east';
					timezoneFound = true;
				} else if (tzString.indexOf('America/Chicago') !== -1 || tzString.indexOf('USA Central') !== -1 || tzString.indexOf('usa_central') !== -1) {
					currentTimezone = 'usa_central';
					timezoneFound = true;
				} else if (tzString.indexOf('America/Denver') !== -1 || tzString.indexOf('USA Mountain') !== -1 || tzString.indexOf('usa_mountain') !== -1) {
					currentTimezone = 'usa_mountain';
					timezoneFound = true;
				} else if (tzString.indexOf('America/Los_Angeles') !== -1 || tzString.indexOf('USA Pacific') !== -1 || tzString.indexOf('usa_pacific') !== -1) {
					currentTimezone = 'usa_pacific';
					timezoneFound = true;
				} else if (tzString.indexOf('Europe/London') !== -1 || tzString.indexOf('Europe West') !== -1 || tzString.indexOf('europe_west') !== -1) {
					currentTimezone = 'europe_west';
					timezoneFound = true;
				}
				
				
				// Si on trouve un timezone et qu'on attend une réponse, mettre à jour immédiatement
				if (timezoneFound && timezoneResponseWaiting) {
					updateTimezoneDisplay();
					timezoneResponseWaiting = false;
					// Limiter le buffer aux 50 dernières lignes pour éviter l'accumulation
					var bufferLines = timezoneMessageBuffer.split('\n');
					if (bufferLines.length > 50) {
						timezoneMessageBuffer = bufferLines.slice(-50).join('\n');
					}
				}
			}
		}
		
		// Chercher les messages de succès explicites (prioritaires)
		if (line.indexOf('Timezone set successfully') !== -1) {
			// Si on a déjà trouvé un timezone, mettre à jour l'affichage
			if (timezoneFound) {
				updateTimezoneDisplay();
			}
			timezoneResponseWaiting = false;
			// Limiter le buffer aux 50 dernières lignes
			var bufferLines = timezoneMessageBuffer.split('\n');
			if (bufferLines.length > 50) {
				timezoneMessageBuffer = bufferLines.slice(-50).join('\n');
			}
		}
		
		// Chercher les messages d'erreur (détection améliorée)
		// Ne traiter les erreurs que si on attend une réponse (timezoneResponseWaiting)
		// pour éviter d'afficher des erreurs lors de requêtes "timezone current" qui réussissent
		if (timezoneResponseWaiting && 
		    (line.indexOf('ERROR') !== -1 || 
		     line.indexOf('Timezone command failed') !== -1 ||
		     (line.indexOf('Timezone file') !== -1 && line.indexOf('not found') !== -1) ||
		     (line.indexOf('failed') !== -1 && line.toLowerCase().indexOf('timezone') !== -1))) {
			var statusMsg = document.getElementById('current-timezone-display');
			if (statusMsg) {
				// Extraire le message d'erreur si possible
				var errorText = 'Error setting timezone';
				var errorDetails = '';
				if (line.indexOf('Timezone file') !== -1 && line.indexOf('not found') !== -1) {
					// Extraire le nom du fichier manquant
					var match = line.match(/Timezone file (.+?) not found/);
					if (match && match[1]) {
						var missingFile = match[1];
						// Extraire juste le nom du timezone (ex: /usr/share/zoneinfo/America/Los_Angeles -> America/Los_Angeles)
						if (missingFile.indexOf('/zoneinfo/') !== -1) {
							missingFile = missingFile.substring(missingFile.indexOf('/zoneinfo/') + '/zoneinfo/'.length);
						}
						errorText = 'Timezone not available on this system';
						errorDetails = 'The timezone "' + missingFile + '" is not installed on the DE10.';
					} else {
						errorText = 'Timezone file not found on system';
					}
				} else if (line.indexOf('exit code:') !== -1) {
					var match = line.match(/exit code: (\d+)/);
					if (match) {
						var exitCode = match[1];
						if (exitCode === '1') {
							errorText = 'Timezone not available on this system';
							errorDetails = 'The selected timezone file is not installed on the DE10.';
						} else {
							errorText = 'Timezone command failed (code: ' + exitCode + ')';
						}
					}
				}
				statusMsg.innerHTML = '<span style="color: #f44336; font-weight: bold;">' + errorText + '</span>' + 
				                     (errorDetails ? '<br><small style="color: #ff9800; font-size: 0.9em;">' + errorDetails + '</small>' : '');
				statusMsg.style.color = '#f44336';
			}
			timezoneResponseWaiting = false;
			// Limiter le buffer aux 50 dernières lignes
			var bufferLines = timezoneMessageBuffer.split('\n');
			if (bufferLines.length > 50) {
				timezoneMessageBuffer = bufferLines.slice(-50).join('\n');
			}
		}
	}
	
	
	return timezoneFound;
}

// Mettre à jour l'affichage du timezone
function updateTimezoneDisplay() {
	
	var display = document.getElementById('current-timezone-display');
	var select = document.getElementById('timezone-select');
	
	if (display) {
		if (currentTimezone) {
			display.textContent = getTimezoneDisplayName(currentTimezone);
			display.style.color = '#4CAF50';
			
		} else {
			display.textContent = 'Not configured';
			display.style.color = '#FF9800';
			
		}
	}
	
	if (select && currentTimezone) {
		select.value = currentTimezone;
	}
	
	// Mettre à jour aussi le label du timezone dans l'horloge
	var tzLabelEl = document.getElementById('timezone-label');
	if (tzLabelEl) {
		if (currentTimezone) {
			tzLabelEl.textContent = getTimezoneDisplayName(currentTimezone);
		} else {
			tzLabelEl.textContent = 'Timezone: Not configured';
		}
	}
	
	// Récupérer l'heure du serveur après un changement de timezone pour mettre à jour l'horloge
	if (currentTimezone) {
		setTimeout(function() {
			fetchServerTime();
		}, 500); // Attendre 500ms pour laisser le timezone se propager
	}
}

// Parser la réponse de la commande system date
function parseServerTimeResponse(message) {
	
	if (!message) {
		return false;
	}
	
	if (!serverTimeWaiting) {
		return false;
	}
	
	serverTimeBuffer += message;
	var lines = serverTimeBuffer.split('\n');
	
	
	for (var i = 0; i < lines.length; i++) {
		var line = lines[i].trim();
		
		// Ignorer les lignes qui commencent par "Executing:" ou autres messages de commande
		if (line.indexOf('Executing:') === 0 || line.length === 0) {
			continue;
		}
		
		// Nettoyer le préfixe "OK : " si présent (format des messages WebSocket de Pauline)
		if (line.indexOf('OK : ') === 0) {
			line = line.substring('OK : '.length).trim();
		}
		
		// Chercher une ligne qui contient une date/heure (format: "Mon Dec 19 23:22:56 UTC 2025" ou "Sat Dec 20 23:22:04 JST 2025")
		// Format typique de la commande date: "Mon Dec 19 23:22:56 UTC 2025" ou "Sat Dec 20 23:22:04 JST 2025"
		// Pattern: jour_semaine mois jour heure:minute:seconde timezone année
		var dateMatch = line.match(/(\w{3})\s+(\w{3})\s+(\d{1,2})\s+(\d{2}):(\d{2}):(\d{2})\s+\w+\s+(\d{4})/);
		if (dateMatch) {
			
			// Extraire les composants de la date directement depuis la chaîne
			// dateMatch[1] = jour semaine (ignoré)
			// dateMatch[2] = mois (ex: "Dec")
			// dateMatch[3] = jour (ex: "20")
			// dateMatch[4] = heures (ex: "23")
			// dateMatch[5] = minutes (ex: "38")
			// dateMatch[6] = secondes (ex: "55")
			// dateMatch[7] = année (ex: "2025")
			
			var monthNames = {
				'Jan': 1, 'Feb': 2, 'Mar': 3, 'Apr': 4, 'May': 5, 'Jun': 6,
				'Jul': 7, 'Aug': 8, 'Sep': 9, 'Oct': 10, 'Nov': 11, 'Dec': 12
			};
			
			var month = monthNames[dateMatch[2]];
			var day = parseInt(dateMatch[3], 10);
			var hours = parseInt(dateMatch[4], 10);
			var minutes = parseInt(dateMatch[5], 10);
			var seconds = parseInt(dateMatch[6], 10);
			var year = parseInt(dateMatch[7], 10);
			
			if (month && day && !isNaN(hours) && !isNaN(minutes) && !isNaN(seconds) && year) {
				// Stocker les composants directement (sans conversion UTC)
				lastServerTimeComponents = {
					hours: hours,
					minutes: minutes,
					seconds: seconds,
					day: day,
					month: month,
					year: year
				};
				lastServerTimeTimestamp = Date.now(); // Timestamp de quand on a reçu cette heure
				
				serverTimeWaiting = false;
				serverTimeBuffer = ''; // Nettoyer le buffer
				
				
				// Mettre à jour l'horloge immédiatement
				updateClockDisplay();
				return true;
			} else {
			}
		}
	}
	
	// Limiter le buffer aux 50 dernières lignes
	var bufferLines = serverTimeBuffer.split('\n');
	if (bufferLines.length > 50) {
		serverTimeBuffer = bufferLines.slice(-50).join('\n');
	}
	
	return false;
}

// Récupérer l'heure depuis le serveur
function fetchServerTime() {
	
	if (typeof ws === 'undefined' || !ws || ws.readyState !== WebSocket.OPEN) {
		return;
	}
	
	if (serverTimeWaiting) {
		return; // Déjà en attente d'une réponse
	}
	
	serverTimeBuffer = '';
	serverTimeWaiting = true;
	
	
	ws.send('system date\n');
	
	// Timeout de sécurité (5 secondes)
	setTimeout(function() {
		if (serverTimeWaiting) {
			serverTimeWaiting = false;
			serverTimeBuffer = '';
		}
	}, 5000);
}

// Mettre à jour l'affichage de l'horloge avec l'heure du serveur
function updateClockDisplay() {
	
	var hours, minutes, seconds, year, month, day;
	
	if (lastServerTimeComponents && lastServerTimeTimestamp) {
		// Utiliser l'heure du serveur et ajouter le temps écoulé depuis la dernière mise à jour
		var elapsedSeconds = Math.floor((Date.now() - lastServerTimeTimestamp) / 1000);
		
		// Calculer la nouvelle heure en ajoutant les secondes écoulées
		var totalSeconds = lastServerTimeComponents.seconds + elapsedSeconds;
		var totalMinutes = lastServerTimeComponents.minutes + Math.floor(totalSeconds / 60);
		var totalHours = lastServerTimeComponents.hours + Math.floor(totalMinutes / 60);
		
		seconds = totalSeconds % 60;
		minutes = totalMinutes % 60;
		hours = totalHours % 24;
		
		// Pour la date, on garde celle du serveur (on ne gère pas le changement de jour pour simplifier)
		// Si on veut gérer le changement de jour, il faudrait utiliser une bibliothèque de date
		day = lastServerTimeComponents.day;
		month = lastServerTimeComponents.month;
		year = lastServerTimeComponents.year;
		
		// Gestion simple du changement de jour (si heures >= 24)
		if (totalHours >= 24) {
			day += Math.floor(totalHours / 24);
			hours = hours % 24;
			// Note: on ne gère pas le changement de mois/année pour simplifier
		}
	} else {
		// Fallback: utiliser l'heure locale si on n'a pas encore reçu l'heure du serveur
		var now = new Date();
		hours = now.getHours();
		minutes = now.getMinutes();
		seconds = now.getSeconds();
		year = now.getFullYear();
		month = now.getMonth() + 1;
		day = now.getDate();
	}
	
	hours = String(hours).padStart(2, '0');
	minutes = String(minutes).padStart(2, '0');
	seconds = String(seconds).padStart(2, '0');
	year = String(year);
	
	// Noms des mois en anglais (3 lettres)
	var monthNames = ['Jan', 'Feb', 'Mar', 'Apr', 'May', 'Jun', 'Jul', 'Aug', 'Sep', 'Oct', 'Nov', 'Dec'];
	// Noms des jours en anglais (3 lettres)
	var dayNames = ['Sun', 'Mon', 'Tue', 'Wed', 'Thu', 'Fri', 'Sat'];
	
	// Convertir le numéro du mois en nom de mois (month est déjà 1-12)
	var monthName = monthNames[month - 1] || 'Jan';
	
	// Calculer le jour de la semaine
	var dateObj = new Date(year, month - 1, day);
	var dayName = dayNames[dateObj.getDay()];
	
	var clockEl = document.getElementById('digital-clock');
	var dateEl = document.getElementById('digital-date');
	var tzLabelEl = document.getElementById('timezone-label');
	
	if (clockEl) {
		clockEl.textContent = hours + ':' + minutes + ':' + seconds;
	}
	
	if (dateEl) {
		// Format: "Mon 20 Dec 2025" (jour de la semaine, jour, mois, année)
		dateEl.textContent = dayName + ' ' + day + ' ' + monthName + ' ' + year;
	}
	
	if (tzLabelEl) {
		if (currentTimezone) {
			tzLabelEl.textContent = getTimezoneDisplayName(currentTimezone);
		} else {
			tzLabelEl.textContent = 'Timezone: Not configured';
		}
	}
}

// Mettre à jour l'horloge numérique (fonction principale appelée périodiquement)
function updateClock() {
	// Mettre à jour l'affichage avec l'heure actuelle (basée sur lastServerTime si disponible)
	updateClockDisplay();
	
	// Récupérer l'heure du serveur toutes les 30 secondes
	if (!serverTimeWaiting && (!lastServerTime || (Date.now() - lastServerTime.getTime()) > 30000)) {
		fetchServerTime();
	}
}

// Intercepter les messages WebSocket pour parser les réponses timezone
function initTimezoneHandler() {
	
	// Hook dans pauline.js pour intercepter les messages
	// On va utiliser window.addEventListener pour capturer les événements personnalisés
	// ou modifier ws.onmessage après initialisation
	
	var checkCount = 0;
	var maxChecks = 100; // 10 secondes max
	
	function tryHook() {
		checkCount++;
		
		
		if (typeof ws !== 'undefined' && ws && ws.onmessage) {
			// Sauvegarder la fonction originale
			var originalOnMessage = ws.onmessage;
			
			
			// Remplacer par notre fonction qui appelle l'original puis parse
			ws.onmessage = function(evt) {
				
				// Appeler la fonction originale
				if (originalOnMessage) {
					try {
						originalOnMessage.call(this, evt);
					} catch (e) {
					}
				} else {
				}
				
				
				// Parser les réponses timezone - TOUJOURS appeler si la fonction existe
				if (evt && evt.data && typeof parseTimezoneResponse === 'function') {
					try {
						parseTimezoneResponse(evt.data);
					} catch (e) {
					}
				} else if (evt && evt.data) {
				}
				
				// Parser les réponses de l'heure du serveur - TOUJOURS appeler si la fonction existe
				if (evt && evt.data && typeof parseServerTimeResponse === 'function') {
					try {
						parseServerTimeResponse(evt.data);
					} catch (e) {
					}
				}
			};
			
			return true;
		}
		
		if (checkCount < maxChecks) {
			setTimeout(tryHook, 100);
		} else {
		}
		
		return false;
	}
	
	tryHook();
}

// Mettre à jour l'indicateur d'état WebSocket
function updateWebSocketStatus() {
	var statusEl = document.getElementById('websocket-status');
	if (!statusEl) return;
	
	if (typeof ws === 'undefined' || !ws) {
		statusEl.textContent = '⚪ WebSocket: Not initialized';
		statusEl.style.backgroundColor = '#ccc';
		statusEl.style.color = '#333';
		return;
	}
	
	var readyState = ws.readyState;
	var states = {
		0: { text: '🟡 WebSocket: Connecting...', bg: '#ffc107', color: '#000' },
		1: { text: '🟢 WebSocket: Connected', bg: '#4CAF50', color: '#fff' },
		2: { text: '🟠 WebSocket: Closing...', bg: '#ff9800', color: '#fff' },
		3: { text: '🔴 WebSocket: Closed', bg: '#f44336', color: '#fff' }
	};
	
	var state = states[readyState] || { text: '⚫ WebSocket: Unknown', bg: '#999', color: '#fff' };
	statusEl.textContent = state.text;
	statusEl.style.backgroundColor = state.bg;
	statusEl.style.color = state.color;
}

// Initialisation quand le DOM est prêt
document.addEventListener('DOMContentLoaded', function() {
	
	// Initialiser l'indicateur WebSocket
	updateWebSocketStatus();
	setInterval(updateWebSocketStatus, 1000); // Mettre à jour toutes les secondes
	
	// Initialiser le handler de messages WebSocket
	setTimeout(initTimezoneHandler, 500);
	
	// Démarrer l'horloge
	updateClock();
	clockUpdateInterval = setInterval(updateClock, 1000);
	
	// Mettre à jour le timezone au chargement après connexion WebSocket
	if (typeof waitForWebSocketConnection === 'function') {
		
		waitForWebSocketConnection(function() {
			
			updateWebSocketStatus(); // Mettre à jour l'indicateur immédiatement
			
			setTimeout(function() {
				updateCurrentTimezone();
				// Récupérer l'heure du serveur après la connexion
				fetchServerTime();
			}, 1000);
		});
	} else {
	}
});

// Nettoyer l'intervalle lors du déchargement
window.addEventListener('beforeunload', function() {
	if (clockUpdateInterval) {
		clearInterval(clockUpdateInterval);
	}
});

