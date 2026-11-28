INSERT INTO lc_conversation_state(user_id,conversation,last_message_id,unread)
SELECT k.user_id,k.conversation,COALESCE(MAX(m.id),0),COUNT(d.message_id)
FROM (
 SELECT low_id user_id,CONCAT('d:',low_id,':',high_id) conversation,0 boundary FROM lc_friends
 UNION ALL SELECT high_id,CONCAT('d:',low_id,':',high_id),0 FROM lc_friends
 UNION ALL SELECT user_id,CONCAT('g:',group_id),joined_after FROM lc_members
) k
LEFT JOIN lc_messages m ON m.conversation=k.conversation AND m.id>k.boundary
LEFT JOIN lc_deliveries d ON d.message_id=m.id AND d.user_id=k.user_id AND d.read_at IS NULL
GROUP BY k.user_id,k.conversation
ON DUPLICATE KEY UPDATE last_message_id=VALUES(last_message_id),unread=VALUES(unread);
