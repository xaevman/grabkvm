output "ssh_clone_url" {
  description = "Use as the git remote: git remote add origin <this>"
  value       = github_repository.this.ssh_clone_url
}

output "html_url" {
  value = github_repository.this.html_url
}
